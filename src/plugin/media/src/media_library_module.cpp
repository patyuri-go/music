#include "plugin/media/media_library_module.h"

#include "cache/cache_library.h"
#include "core/config.h"
#include "core/lua_enums.h"
#include "core/request_cancel.h"
#include "core/task_pool.h"
#include "io/byte_io.h"
#include "media/domain.h"
#include "media/library.h"
#include "media/source_ref.h"
#include "media/stream_resolve.h"
#include "plugin/byte_io.h"

#include <sol/sol.hpp>
#include <sol/utility/is_integer.hpp>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace musicd::plugin {
namespace {

constexpr const char *kCatalogFunctions[] = {
    "get_tracks", "get_album", "get_artist", "list_album_tracks",
    "list_artist_albums"};

constexpr const char *kPlaylistFunctions[] = {"list_playlists",
                                              "get_playlist"};
constexpr const char *kPlaylistWriterFunctions[] = {
    "create_playlist", "rename_playlist", "update_description",
    "delete_playlist", "add_tracks",       "remove_tracks",
    "move_track",      "clear_playlist"};
constexpr const char *kStreamFunctions[] = {"resolve_playback"};
constexpr const char *kArtworkFunctions[] = {"get_artwork",
                                             "artwork_location"};
constexpr const char *kLyricsFunctions[] = {"get_lyrics"};
constexpr const char *kInfoFunctions[] = {"get_album_info",
                                         "get_artist_info"};
constexpr const char *kSearchFunctions[] = {"search"};

#define MUSICD_LUA_ENUM_ITEM(name, wire) {wire, wire},
constexpr musicd::LuaEnumItem kEntityTypeItems[] = {
    MEDIA_LIBRARY_ENTITY_TYPE_TABLE(MUSICD_LUA_ENUM_ITEM)};
constexpr musicd::LuaEnumItem kLyricsModeItems[] = {
    MEDIA_LIBRARY_LYRICS_MODE_TABLE(MUSICD_LUA_ENUM_ITEM)};
constexpr musicd::LuaEnumItem kLyricItemKindItems[] = {
    MEDIA_LIBRARY_LYRIC_ITEM_KIND_TABLE(MUSICD_LUA_ENUM_ITEM)};
constexpr musicd::LuaEnumItem kStreamIntentItems[] = {
    MEDIA_LIBRARY_STREAM_INTENT_TABLE(MUSICD_LUA_ENUM_ITEM)};
constexpr musicd::LuaEnumItem kCapabilityIdItems[] = {
    MEDIA_LIBRARY_CAPABILITY_ID_TABLE(MUSICD_LUA_ENUM_ITEM)};
#undef MUSICD_LUA_ENUM_ITEM

constexpr musicd::LuaEnumTable kMediaEnums[] = {
    {"entity_type", kEntityTypeItems,
     sizeof(kEntityTypeItems) / sizeof(kEntityTypeItems[0])},
    {"lyrics_mode", kLyricsModeItems,
     sizeof(kLyricsModeItems) / sizeof(kLyricsModeItems[0])},
    {"lyric_item_kind", kLyricItemKindItems,
     sizeof(kLyricItemKindItems) / sizeof(kLyricItemKindItems[0])},
    {"stream_intent", kStreamIntentItems,
     sizeof(kStreamIntentItems) / sizeof(kStreamIntentItems[0])},
    {"capability_id", kCapabilityIdItems,
     sizeof(kCapabilityIdItems) / sizeof(kCapabilityIdItems[0])},
};

// host.register_library 的失败返回值：nil, message。
sol::variadic_results register_error(lua_State *L, const std::string &message) {
  sol::variadic_results out;
  out.push_back(sol::object(L, sol::lua_nil));
  out.push_back(sol::make_object(L, message));
  return out;
}

constexpr const char *kImageCacheOpenMeta = "musicd.media.image_cache_open";
constexpr int kImageMinSide = 16;
constexpr int kImageMaxSide = 2048;

sol::variadic_results image_cache_reject(sol::state_view view,
                                         const char *code,
                                         const std::string &message,
                                         bool retryable = false) {
  sol::table error = view.create_table(0, 3);
  error["code"] = std::string(code);
  error["message"] = message;
  error["retryable"] = retryable;
  sol::variadic_results out;
  out.push_back(sol::lua_nil);
  out.push_back(error);
  return out;
}

int image_cache_reject_raw(lua_State *L, const char *code,
                           const std::string &message,
                           bool retryable = false) {
  sol::state_view view(L);
  sol::table error = view.create_table(0, 3);
  error["code"] = std::string(code);
  error["message"] = message;
  error["retryable"] = retryable;
  sol::stack::push(L, sol::lua_nil);
  sol::stack::push(L, error);
  return 2;
}

struct LuaFailure {
  std::string code = "provider_unavailable";
  std::string message;
  bool retryable = false;
};

bool read_lua_failure(const sol::object &value, LuaFailure &out,
                      std::string &error) {
  if (value.get_type() == sol::type::string) {
    out.code = "provider_unavailable";
    out.message = value.as<std::string>();
    out.retryable = false;
    return true;
  }
  if (value.get_type() != sol::type::table) {
    error = "错误信息必须是字符串或 {code, message, retryable} 表";
    return false;
  }
  const sol::table table = value.as<sol::table>();
  const sol::object code = table.get<sol::object>("code");
  const sol::object message = table.get<sol::object>("message");
  const sol::object retryable = table.get<sol::object>("retryable");
  if (code.get_type() != sol::type::string || code.as<std::string>().empty()) {
    out.code = "provider_unavailable";
  } else {
    out.code = code.as<std::string>();
  }
  if (message.get_type() == sol::type::string) {
    out.message = message.as<std::string>();
  } else {
    out.message = out.code;
  }
  if (retryable.get_type() == sol::type::boolean) {
    out.retryable = retryable.as<bool>();
  }
  return true;
}

bool read_image_side(const sol::object &value, const char *name,
                     std::optional<int> &out, std::string &error) {
  if (value.get_type() == sol::type::lua_nil) {
    out.reset();
    return true;
  }
  if (!sol::utility::is_integer(value)) {
    error = std::string(name) + " 必须是整数";
    return false;
  }
  const lua_Integer number = value.as<lua_Integer>();
  if (number < kImageMinSide || number > kImageMaxSide) {
    error = std::string(name) + " 必须在 16..2048 之间";
    return false;
  }
  out = static_cast<int>(number);
  return true;
}

bool read_image_descriptor(const sol::table &table,
                           media_library::ImageCacheDescriptor &out,
                           std::string &error) {
  const sol::object resource = table.get<sol::object>("resource_id");
  if (resource.get_type() != sol::type::string ||
      resource.as<std::string>().empty()) {
    error = "descriptor.resource_id 必须是非空字符串";
    return false;
  }
  out.resource_id = resource.as<std::string>();

  const sol::object variant = table.get<sol::object>("variant");
  if (variant.get_type() == sol::type::lua_nil) {
    out.variant = "primary";
  } else if (variant.get_type() != sol::type::string ||
             variant.as<std::string>().empty()) {
    error = "descriptor.variant 必须是非空字符串";
    return false;
  } else {
    out.variant = variant.as<std::string>();
  }

  if (!read_image_side(table.get<sol::object>("width"), "descriptor.width",
                       out.width, error) ||
      !read_image_side(table.get<sol::object>("height"), "descriptor.height",
                       out.height, error)) {
    return false;
  }
  if (out.width.has_value() && !out.height.has_value()) {
    out.height = out.width;
  } else if (out.height.has_value() && !out.width.has_value()) {
    out.width = out.height;
  }
  return true;
}

bool resource_library_id(std::string_view resource_id, std::string &out) {
  const std::size_t first = resource_id.find(':');
  if (first == std::string_view::npos || first == 0) {
    return false;
  }
  const std::size_t second = resource_id.find(':', first + 1);
  if (second == std::string_view::npos || second == first + 1 ||
      second + 1 >= resource_id.size()) {
    return false;
  }
  out.assign(resource_id.substr(0, first));
  return true;
}

sol::table make_image_cache_ctx(sol::state_view view,
                                const media_library::ImageCacheDescriptor &desc,
                                const std::string &mime_type) {
  sol::table ctx = view.create_table(0, 6);
  ctx["resource_id"] = desc.resource_id;
  ctx["variant"] = desc.variant;
  ctx["mime_type"] = mime_type;
  if (desc.width.has_value()) {
    ctx["width"] = *desc.width;
  }
  if (desc.height.has_value()) {
    ctx["height"] = *desc.height;
  }
  return ctx;
}

int ref_from_object(sol::state_view view, const sol::object &value) {
  lua_State *L = view.lua_state();
  sol::stack::push(L, value);
  return luaL_ref(L, LUA_REGISTRYINDEX);
}

} // namespace

// ---------------------------------------------------------------------------
// host.image_cache 的异步打开

using ImageOpenPtr = std::shared_ptr<MediaPendingImageOpen>;

struct MediaPendingImageOpen final : PluginAwaitable {
  MediaPendingImageOpen(std::shared_ptr<PluginExecutor> executor,
                        ByteIoSubmit reader_submit)
      : executor_(std::move(executor)),
        reader_submit_(std::move(reader_submit)) {}

  const std::shared_ptr<PluginExecutor> &executor() const {
    return executor_;
  }

  const std::shared_ptr<media_library::RequestCancel> &
  cancel_token() const noexcept {
    return cancel_token_;
  }

  bool is_cancelled() const noexcept {
    return cancelled_.load(std::memory_order_acquire);
  }

  bool ready() const noexcept override {
    return ready_.load(std::memory_order_acquire);
  }

  bool mark_awaiting() noexcept {
    bool expected = false;
    return awaiting_.compare_exchange_strong(expected, true,
                                             std::memory_order_acq_rel);
  }

  void clear_awaiting() noexcept {
    awaiting_.store(false, std::memory_order_release);
  }

  bool complete(std::unique_ptr<io::IByteReader> reader) {
    if (!reader) {
      fail("internal", "图片缓存没有返回 reader", false);
      return false;
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (resolved_ || cancelled_.load(std::memory_order_acquire)) {
        return false;
      }
      result_ok_ = true;
      reader_ = std::move(reader);
      resolved_ = true;
      ready_.store(true, std::memory_order_release);
    }
    wake();
    return true;
  }

  void fail(std::string code, std::string message, bool retryable) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (resolved_ || cancelled_.load(std::memory_order_acquire)) {
        return;
      }
      if (code.empty()) {
        code = "internal";
      }
      result_ok_ = false;
      error_code_ = std::move(code);
      error_message_ = std::move(message);
      error_retryable_ = retryable;
      resolved_ = true;
      ready_.store(true, std::memory_order_release);
    }
    wake();
  }

  void cancel() noexcept override {
    try {
      if (cancel_token_) {
        cancel_token_->cancel(media_library::StopReason::ClientGone);
      }
      std::unique_ptr<io::IByteReader> to_close;
      bool notify = false;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (taken_) {
          return;
        }
        if (!resolved_) {
          cancelled_.store(true, std::memory_order_release);
          result_ok_ = false;
          error_code_ = "cancelled";
          error_message_ = "图片缓存打开已取消";
          error_retryable_ = false;
          resolved_ = true;
          ready_.store(true, std::memory_order_release);
          notify = true;
        } else if (result_ok_) {
          cancelled_.store(true, std::memory_order_release);
          result_ok_ = false;
          error_code_ = "cancelled";
          error_message_ = "图片缓存打开已取消";
          error_retryable_ = false;
          to_close = std::move(reader_);
          notify = true;
        } else {
          cancelled_.store(true, std::memory_order_release);
        }
      }
      if (to_close) {
        to_close->abort();
      }
      if (notify) {
        wake();
      }
    } catch (...) {
    }
  }

  int push_results(sol::state_view view) override {
    lua_State *L = view.lua_state();
    bool ok = false;
    std::unique_ptr<io::IByteReader> reader;
    std::string code;
    std::string message;
    bool retryable = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      awaiting_.store(false, std::memory_order_release);
      if (!resolved_) {
        code = "internal";
        message = "图片缓存打开尚未完成";
      } else if (taken_) {
        code = "invalid_request";
        message = "图片缓存结果已被取走";
      } else if (!result_ok_) {
        taken_ = true;
        code = error_code_;
        message = error_message_;
        retryable = error_retryable_;
      } else {
        taken_ = true;
        ok = true;
        reader = std::move(reader_);
      }
    }
    if (!ok) {
      return image_cache_reject_raw(L, code.c_str(), message, retryable);
    }
    try {
      sol::object handle =
          wrap_byte_reader(view, executor_, std::move(reader), reader_submit_);
      sol::stack::push(L, handle);
      sol::stack::push(L, sol::lua_nil);
      return 2;
    } catch (...) {
      return image_cache_reject_raw(L, "internal", "无法构造图片 reader");
    }
  }

private:
  void wake() noexcept {
    if (!executor_) {
      return;
    }
    try {
      executor_->post([] {});
    } catch (...) {
    }
  }

  std::shared_ptr<PluginExecutor> executor_;
  std::shared_ptr<media_library::RequestCancel> cancel_token_ =
      std::make_shared<media_library::RequestCancel>();
  ByteIoSubmit reader_submit_;
  std::mutex mutex_;
  std::atomic<bool> ready_{false};
  std::atomic<bool> awaiting_{false};
  std::atomic<bool> cancelled_{false};
  bool resolved_ = false;
  bool result_ok_ = false;
  bool taken_ = false;
  std::unique_ptr<io::IByteReader> reader_;
  std::string error_code_;
  std::string error_message_;
  bool error_retryable_ = false;
};

struct ImageCacheOpenRequest {
  media_library::ImageCacheDescriptor descriptor;
  std::string mime_type;
  std::atomic<int> source_ref{LUA_NOREF};
  std::atomic<int> validate_ref{LUA_NOREF};

  int take_source_ref() noexcept {
    return source_ref.exchange(LUA_NOREF, std::memory_order_acq_rel);
  }
  int take_validate_ref() noexcept {
    return validate_ref.exchange(LUA_NOREF, std::memory_order_acq_rel);
  }
};

struct MediaImageCacheState final
    : std::enable_shared_from_this<MediaImageCacheState> {
  std::shared_ptr<PluginExecutor> executor;
  std::shared_ptr<media_library::CacheLibrary> cache;
  std::shared_ptr<musicd::ITaskPool> pool;
  std::shared_ptr<musicd::ITaskPool> byte_pool;
  lua_State *lua = nullptr;
  std::string plugin_id;
  std::shared_ptr<media_library::RequestCancel> shutdown_cancel =
      std::make_shared<media_library::RequestCancel>();

  std::mutex mutex;
  std::unordered_set<std::string> allowed_library_ids;
  std::vector<std::weak_ptr<MediaPendingImageOpen>> pending;
  bool closed = false;
  std::atomic<bool> closed_flag{false};

  bool is_closed() const noexcept {
    return closed_flag.load(std::memory_order_acquire);
  }

  bool is_library_allowed(const std::string &library_id) {
    std::lock_guard<std::mutex> lock(mutex);
    return !closed && allowed_library_ids.count(library_id) != 0;
  }

  void set_libraries(const std::vector<std::string> &library_ids) {
    std::lock_guard<std::mutex> lock(mutex);
    allowed_library_ids.clear();
    allowed_library_ids.insert(library_ids.begin(), library_ids.end());
  }

  bool add_pending(const std::shared_ptr<MediaPendingImageOpen> &pending_open) {
    std::lock_guard<std::mutex> lock(mutex);
    if (closed) {
      return false;
    }
    pending.erase(
        std::remove_if(pending.begin(), pending.end(),
                       [](const std::weak_ptr<MediaPendingImageOpen> &weak) {
                         return weak.expired();
                       }),
        pending.end());
    pending.push_back(pending_open);
    return true;
  }

  void release_ref(int ref) {
    if (ref == LUA_NOREF || ref == LUA_REFNIL || !executor) {
      return;
    }
    try {
      executor->post([weak = weak_from_this(), ref] {
        auto state = weak.lock();
        if (!state || !state->lua) {
          return;
        }
        luaL_unref(state->lua, LUA_REGISTRYINDEX, ref);
      });
    } catch (...) {
    }
  }

  void close() noexcept {
    std::vector<std::weak_ptr<MediaPendingImageOpen>> copy;
    {
      std::lock_guard<std::mutex> lock(mutex);
      closed = true;
      closed_flag.store(true, std::memory_order_release);
      copy.swap(pending);
    }
    if (shutdown_cancel) {
      shutdown_cancel->cancel(media_library::StopReason::ClientGone);
    }
    for (const auto &weak : copy) {
      if (auto pending_open = weak.lock()) {
        pending_open->cancel();
      }
    }
  }
};

struct ImageSourceProvider {
  std::shared_ptr<MediaImageCacheState> state;
  std::shared_ptr<MediaPendingImageOpen> pending;
  std::shared_ptr<ImageCacheOpenRequest> request;

  std::mutex mutex;
  bool used = false;
  bool failed = false;
  LuaFailure failure;

  bool was_used() {
    std::lock_guard<std::mutex> lock(mutex);
    return used;
  }

  bool has_failed() {
    std::lock_guard<std::mutex> lock(mutex);
    return failed;
  }

  LuaFailure last_failure() {
    std::lock_guard<std::mutex> lock(mutex);
    return failure;
  }

  Result<std::unique_ptr<io::IByteReader>> operator()() {
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (used) {
        return Result<std::unique_ptr<io::IByteReader>>::failure(Error::make(
            ErrorCode::Internal, "图片 source 已被消费"));
      }
      used = true;
    }

    auto finish_failure = [this](LuaFailure value) {
      {
        std::lock_guard<std::mutex> lock(mutex);
        failure = std::move(value);
        failed = true;
      }
      Error error = Error::make(parse_error_code(failure.code),
                                failure.message);
      error.retryable = failure.retryable;
      return Result<std::unique_ptr<io::IByteReader>>::failure(
          std::move(error));
    };

    if (pending->is_cancelled() || state->is_closed()) {
      state->release_ref(request->take_source_ref());
      return finish_failure(
          LuaFailure{"cancelled", "图片缓存打开已取消", false});
    }

    const int ref = request->take_source_ref();
    if (ref == LUA_NOREF || ref == LUA_REFNIL) {
      return finish_failure(
          LuaFailure{"invalid_request", "source 回调已释放", false});
    }

    struct SourceCallState {
      std::unique_ptr<io::IByteReader> reader;
      bool source_ok = false;
      LuaFailure source_failure;
    };
    auto source_result = std::make_shared<SourceCallState>();
    std::string call_error;

    auto push_call = [ref, descriptor = request->descriptor,
                      mime_type = request->mime_type](
                         sol::state_view view) -> int {
      lua_State *L = view.lua_state();
      lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
      sol::stack::push(view,
                       make_image_cache_ctx(view, descriptor, mime_type));
      return 1;
    };

    auto read_results = [source_result](sol::state_view view,
                                        int result_count, std::string &) {
      if (result_count <= 0) {
        source_result->source_failure = LuaFailure{
            "invalid_request", "source 没有返回值", false};
        return true;
      }
      const sol::object first = sol::stack::get<sol::object>(view, 1);
      if (first.get_type() == sol::type::lua_nil) {
        if (result_count < 2) {
          source_result->source_failure =
              LuaFailure{"invalid_request",
                         "source 返回 nil 但没有错误信息", false};
          return true;
        }
        std::string parse_error;
        if (!read_lua_failure(
                sol::stack::get<sol::object>(view, 2),
                source_result->source_failure, parse_error)) {
          source_result->source_failure =
              LuaFailure{"invalid_request", parse_error, false};
        }
        return true;
      }

      auto taken = take_byte_reader(first);
      if (!taken.ok()) {
        const Error &error = taken.error();
        source_result->source_failure =
            LuaFailure{std::string(error_code_name(error.code)),
                       error.message, error.retryable};
        return true;
      }
      source_result->reader = std::move(taken).value();
      source_result->source_ok = true;
      return true;
    };

    LuaCallStatus status = LuaCallStatus::Error;
    try {
      status = state->executor->call_lua(push_call, read_results,
                                         pending->cancel_token(), call_error);
    } catch (...) {
      call_error = "调用 source 失败";
    }

    state->release_ref(ref);

    if (status == LuaCallStatus::Stopped) {
      return finish_failure(
          LuaFailure{"cancelled", "图片缓存打开已取消", false});
    }
    if (status == LuaCallStatus::Error) {
      return finish_failure(LuaFailure{
          "internal", call_error.empty() ? "调用 source 失败" : call_error,
          false});
    }
    if (!source_result->source_ok) {
      return finish_failure(std::move(source_result->source_failure));
    }
    if (!source_result->reader) {
      return finish_failure(LuaFailure{"provider_unavailable",
                                       "source 没有返回 reader", false});
    }
    return Result<std::unique_ptr<io::IByteReader>>::success(
        std::move(source_result->reader));
  }
};

media_library::CacheValidation
validate_image_cache(const std::shared_ptr<MediaImageCacheState> &state,
                     const std::shared_ptr<ImageCacheOpenRequest> &request) {
  struct ValidateCallState {
    media_library::CacheValidation value;
  };
  auto validate_result = std::make_shared<ValidateCallState>();
  if (state->is_closed()) {
    return validate_result->value;
  }
  const int ref = request->take_validate_ref();
  if (ref == LUA_NOREF || ref == LUA_REFNIL) {
    return validate_result->value;
  }

  auto push_call = [ref, descriptor = request->descriptor,
                    mime_type = request->mime_type](
                       sol::state_view view) -> int {
    lua_State *L = view.lua_state();
    lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
    sol::stack::push(view, make_image_cache_ctx(view, descriptor, mime_type));
    return 1;
  };

  auto read_results = [validate_result](sol::state_view view,
                                        int result_count, std::string &) {
    auto &out = validate_result->value;
    out.ok = false;
    out.changed = false;
    out.etag.clear();
    if (result_count <= 0) {
      return true;
    }
    const sol::object first = sol::stack::get<sol::object>(view, 1);
    if (first.get_type() == sol::type::string) {
      out.ok = true;
      out.etag = first.as<std::string>();
      return true;
    }
    if (first.get_type() == sol::type::table) {
      const sol::table table = first.as<sol::table>();
      const sol::object etag = table.get<sol::object>("etag");
      if (etag.get_type() == sol::type::string) {
        out.ok = true;
        out.etag = etag.as<std::string>();
      }
      const sol::object changed = table.get<sol::object>("changed");
      if (changed.get_type() == sol::type::boolean) {
        out.changed = changed.as<bool>();
      }
    }
    return true;
  };

  std::string call_error;
  LuaCallStatus status = LuaCallStatus::Error;
  try {
    status = state->executor->call_lua(push_call, read_results,
                                       state->shutdown_cancel, call_error);
  } catch (...) {
    call_error = "调用 validate 失败";
  }
  state->release_ref(ref);
  if (status != LuaCallStatus::Ok) {
    return media_library::CacheValidation{};
  }
  return std::move(validate_result->value);
}

void run_image_cache_open(const std::shared_ptr<MediaImageCacheState> &state,
                          const std::shared_ptr<MediaPendingImageOpen> &pending,
                          const std::shared_ptr<ImageCacheOpenRequest> &request) {
  if (pending->is_cancelled() || state->is_closed()) {
    pending->cancel();
    state->release_ref(request->take_source_ref());
    return;
  }

  auto provider = std::make_shared<ImageSourceProvider>();
  provider->state = state;
  provider->pending = pending;
  provider->request = request;
  std::unique_ptr<io::IByteReader> reader;
  LuaFailure failure;
  bool have_failure = false;

  if (state->cache && state->cache->ready() && state->cache->enabled()) {
    media_library::CacheValidator validator;
    if (request->validate_ref.load(std::memory_order_acquire) != LUA_NOREF) {
      validator = [state, request]() {
        return validate_image_cache(state, request);
      };
    }
    try {
      auto opened = state->cache->open(
          request->descriptor,
          [provider]() mutable { return (*provider)(); }, request->mime_type,
          std::move(validator));
      if (opened.ok()) {
        reader = std::move(opened).value();
      } else {
        const Error &error = opened.error();
        failure = LuaFailure{std::string(error_code_name(error.code)),
                             error.message, error.retryable};
        have_failure = true;
      }
    } catch (...) {
      failure = LuaFailure{"internal", "图片缓存打开失败", false};
      have_failure = true;
    }
  }

  if (!reader) {
    if (provider->was_used() && provider->has_failed()) {
      failure = provider->last_failure();
      have_failure = true;
    } else {
      auto sourced = (*provider)();
      if (sourced.ok()) {
        reader = std::move(sourced).value();
      } else {
        const Error &error = sourced.error();
        failure = LuaFailure{std::string(error_code_name(error.code)),
                             error.message, error.retryable};
        have_failure = true;
      }
    }
  }

  if (!reader) {
    if (!have_failure) {
      failure = LuaFailure{"provider_unavailable", "图片缓存没有返回 reader",
                           false};
    }
    state->release_ref(request->take_source_ref());
    pending->fail(failure.code, failure.message, failure.retryable);
    return;
  }

  auto *metadata = io::as_stream_metadata(reader.get());
  if (metadata != nullptr) {
    Status prepared = Status::success();
    try {
      prepared = metadata->prepare();
    } catch (...) {
      prepared = Status::failure(Error::make(ErrorCode::Internal,
                                             "准备图片 reader 失败"));
    }
    if (!prepared.ok()) {
      const Error &error = prepared.error();
      LuaFailure prepare_failure{
          std::string(error_code_name(error.code)), error.message,
          error.retryable};
      if (provider->was_used() && provider->has_failed()) {
        prepare_failure = provider->last_failure();
      }
      reader->abort();
      state->release_ref(request->take_source_ref());
      pending->fail(prepare_failure.code, prepare_failure.message,
                    prepare_failure.retryable);
      return;
    }
  }

  if (pending->is_cancelled() || state->is_closed()) {
    reader->abort();
    pending->cancel();
    state->release_ref(request->take_source_ref());
    return;
  }

  pending->complete(std::move(reader));
  state->release_ref(request->take_source_ref());
}

// ---------------------------------------------------------------------------
// host.image_cache.open 的 Lua 句柄

ImageOpenPtr *image_open_at(lua_State *L, int index) {
  return static_cast<ImageOpenPtr *>(
      luaL_testudata(L, index, kImageCacheOpenMeta));
}

void push_image_open_handle(lua_State *L, ImageOpenPtr pending) {
  void *memory = lua_newuserdatauv(L, sizeof(ImageOpenPtr), 0);
  new (memory) ImageOpenPtr(std::move(pending));
  sol::object metatable = sol::state_view(L).registry()[kImageCacheOpenMeta];
  sol::stack::push(L, metatable);
  lua_setmetatable(L, -2);
}

int lua_image_open_await(lua_State *L) {
  ImageOpenPtr *slot = image_open_at(L, 1);
  if (slot == nullptr || !*slot) {
    return image_cache_reject_raw(L, "internal", "无效的图片缓存句柄");
  }
  MediaPendingImageOpen *pending = slot->get();
  if (!pending->mark_awaiting()) {
    return image_cache_reject_raw(L, "invalid_request", "该请求已在等待中");
  }
  int count = 0;
  if (PluginExecutor *executor = pending->executor().get()) {
    count = executor->await(*slot);
  }
  if (count == 0 && pending->ready()) {
    count = pending->push_results(sol::state_view(L));
  }
  pending->clear_awaiting();
  if (count == 0) {
    return image_cache_reject_raw(L, "internal", "无法等待图片缓存结果");
  }
  return count;
}

int lua_image_open_cancel(lua_State *L) {
  ImageOpenPtr *slot = image_open_at(L, 1);
  if (slot != nullptr && *slot) {
    (*slot)->cancel();
  }
  return 0;
}

int lua_image_open_gc(lua_State *L) {
  ImageOpenPtr *slot = image_open_at(L, 1);
  if (slot != nullptr) {
    if (*slot) {
      (*slot)->cancel();
    }
    std::destroy_at(slot);
  }
  return 0;
}

void ensure_image_open_metatable(sol::state_view view) {
  sol::table registry = view.registry();
  const sol::object existing = registry.get<sol::object>(kImageCacheOpenMeta);
  if (existing.get_type() == sol::type::table) {
    return;
  }
  sol::table metatable = view.create_table();
  metatable["await"] = &lua_image_open_await;
  metatable["cancel"] = &lua_image_open_cancel;
  metatable["__index"] = metatable;
  metatable["__gc"] = &lua_image_open_gc;
  metatable["__metatable"] = std::string(kImageCacheOpenMeta);
  registry[kImageCacheOpenMeta] = metatable;
}

ByteIoSubmit
make_image_reader_submit(const std::shared_ptr<MediaImageCacheState> &state) {
  std::weak_ptr<MediaImageCacheState> weak = state;
  return [weak](std::function<void()> task) -> bool {
    auto locked = weak.lock();
    if (!locked || locked->is_closed() || !locked->byte_pool) {
      return false;
    }
    try {
      return locked->byte_pool->submit(
                 [task = std::move(task)](RequestCancel &) { task(); }) ==
             SubmitOutcome::Accepted;
    } catch (...) {
      return false;
    }
  };
}

sol::variadic_results
lua_image_cache_open(lua_State *L,
                     const std::shared_ptr<MediaImageCacheState> &state,
                     sol::variadic_args args) {
  sol::state_view view(L);
  if (!state) {
    return image_cache_reject(view, "internal", "缺少插件状态");
  }
  if (args.size() < 2) {
    return image_cache_reject(view, "invalid_request",
                              "image_cache.open 需要 descriptor 和 source");
  }
  const sol::object descriptor_obj = args[0];
  if (descriptor_obj.get_type() != sol::type::table) {
    return image_cache_reject(view, "invalid_request",
                              "descriptor 必须是表");
  }
  const sol::object source_obj = args[1];
  if (source_obj.get_type() != sol::type::function) {
    return image_cache_reject(view, "invalid_request",
                              "source 必须是函数");
  }

  media_library::ImageCacheDescriptor descriptor;
  std::string parse_error;
  if (!read_image_descriptor(descriptor_obj.as<sol::table>(), descriptor,
                             parse_error)) {
    return image_cache_reject(view, "invalid_request", parse_error);
  }

  std::string library_id;
  if (!resource_library_id(descriptor.resource_id, library_id)) {
    return image_cache_reject(
        view, "invalid_request",
        "descriptor.resource_id 必须形如 library_id:entity_type:entity_id");
  }
  if (!state->is_library_allowed(library_id)) {
    return image_cache_reject(view, "permission_denied",
                              "无权访问该 library_id: " + library_id);
  }

  std::string mime_type = "image/jpeg";
  int validate_ref = LUA_NOREF;
  if (args.size() >= 3) {
    const sol::object options_obj = args[2];
    if (options_obj.get_type() != sol::type::lua_nil) {
      if (options_obj.get_type() != sol::type::table) {
        return image_cache_reject(view, "invalid_request",
                                  "options 必须是表");
      }
      const sol::table options = options_obj.as<sol::table>();
      const sol::object mime_obj = options.get<sol::object>("mime_type");
      if (mime_obj.get_type() != sol::type::lua_nil) {
        if (mime_obj.get_type() != sol::type::string ||
            mime_obj.as<std::string>().empty()) {
          return image_cache_reject(view, "invalid_request",
                                    "options.mime_type 必须是非空字符串");
        }
        mime_type = mime_obj.as<std::string>();
      }
      const sol::object validate_obj = options.get<sol::object>("validate");
      if (validate_obj.get_type() != sol::type::lua_nil) {
        if (validate_obj.get_type() != sol::type::function) {
          return image_cache_reject(view, "invalid_request",
                                    "options.validate 必须是函数");
        }
        validate_ref = ref_from_object(view, validate_obj);
      }
    }
  }

  auto request = std::make_shared<ImageCacheOpenRequest>();
  request->descriptor = std::move(descriptor);
  request->mime_type = std::move(mime_type);
  request->source_ref.store(ref_from_object(view, source_obj),
                            std::memory_order_release);
  request->validate_ref.store(validate_ref, std::memory_order_release);

  ImageOpenPtr pending;
  try {
    pending = std::make_shared<MediaPendingImageOpen>(
        state->executor, make_image_reader_submit(state));
  } catch (...) {
    state->release_ref(request->take_source_ref());
    state->release_ref(request->take_validate_ref());
    return image_cache_reject(view, "internal", "创建图片缓存请求失败");
  }

  if (!state->add_pending(pending)) {
    state->release_ref(request->take_source_ref());
    state->release_ref(request->take_validate_ref());
    pending->cancel();
    push_image_open_handle(L, std::move(pending));
    sol::variadic_results out;
    out.push_back(sol::stack::pop<sol::object>(L));
    return out;
  }

  bool submitted = false;
  try {
    if (state->pool) {
      submitted =
          state->pool->submit([state, pending, request](RequestCancel &) {
            run_image_cache_open(state, pending, request);
          }) == SubmitOutcome::Accepted;
    }
  } catch (...) {
    submitted = false;
  }
  if (!submitted) {
    pending->fail("provider_unavailable", "图片缓存工作队列繁忙", true);
    state->release_ref(request->take_source_ref());
    state->release_ref(request->take_validate_ref());
  }

  try {
    if (state->executor) {
      state->executor->track(pending);
      state->executor->bind_coroutine_cleanup(
          [weak = std::weak_ptr<MediaPendingImageOpen>(pending)] {
            if (auto locked = weak.lock()) {
              locked->cancel();
            }
          });
    }
  } catch (...) {
  }

  push_image_open_handle(L, std::move(pending));
  sol::variadic_results out;
  out.push_back(sol::stack::pop<sol::object>(L));
  return out;
}

MediaLibraryModule::MediaLibraryModule(
    std::shared_ptr<media_library::LibraryRegistry> registry,
    std::shared_ptr<media_library::LibraryPriorityTable> priorities,
    std::vector<std::string> reserved_library_ids,
    std::shared_ptr<media_library::CacheLibrary> cache)
    : registry_(std::move(registry)), priorities_(std::move(priorities)),
      cache_(std::move(cache)) {
  reserved_library_ids_.reserve(reserved_library_ids.size());
  for (std::string &id : reserved_library_ids) {
    reserved_library_ids_.insert(std::move(id));
  }
  musicd::TaskPoolOptions pool_options;
  pool_options.workers = 4;
  pool_options.queue_capacity = 64;
  image_pool_ = musicd::make_task_pool(pool_options);
  image_byte_pool_ = musicd::make_task_pool(pool_options);
}

Status MediaLibraryModule::install(const PluginModuleContext &ctx) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (states_.count(ctx.plugin_id) != 0) {
    return Status::failure(media_library::Error::make(
        media_library::ErrorCode::Internal,
        "plugin state already exists: " + ctx.plugin_id));
  }

  auto state = std::make_unique<PluginState>();
  state->plugin_id = ctx.plugin_id;
  state->directory = ctx.directory;
  state->executor = ctx.executor;
  PluginState *raw = state.get();
  states_.emplace(ctx.plugin_id, std::move(state));

  sol::table host = ctx.host_table;
  if (!host.valid()) {
    states_.erase(ctx.plugin_id);
    return Status::failure(media_library::Error::make(
        media_library::ErrorCode::Internal, "host table is not a table"));
  }

  // media 的 5 个枚举表与 core 注入的 2 个表合并；host.enums 本身仍是
  // 只读代理，重复注入同名枚举时覆盖旧表。
  lua_State *L = ctx.lua.lua_state();
  sol::stack::push(L, host);
  musicd::inject_lua_enums(L, -1, kMediaEnums,
                           sizeof(kMediaEnums) / sizeof(kMediaEnums[0]));
  lua_pop(L, 1);

  auto image_state = std::make_shared<MediaImageCacheState>();
  image_state->executor = ctx.executor;
  image_state->cache = cache_;
  image_state->pool = image_pool_;
  image_state->byte_pool = image_byte_pool_;
  image_state->lua = L;
  image_state->plugin_id = ctx.plugin_id;
  raw->image_cache = image_state;

  ensure_image_open_metatable(ctx.lua);
  sol::state_view image_view = ctx.lua;
  sol::table image_cache = image_view.create_table();
  image_cache["open"] = [image_state](sol::this_state ts,
                                      sol::variadic_args args)
      -> sol::variadic_results {
    return lua_image_cache_open(ts.lua_state(), image_state, args);
  };
  host["image_cache"] = image_cache;

  // 按值捕获保留 ID 集合：Lua 回调的生命周期可能跨越模块成员变化。
  host["register_library"] =
      [raw, reserved = reserved_library_ids_](
          sol::this_state ts, sol::variadic_args args)
      -> sol::variadic_results {
    lua_State *L = ts.lua_state();
    if (raw == nullptr) {
      return register_error(L, "internal error: missing plugin state");
    }
    if (args.size() < 1) {
      return register_error(L, "register_library 需要一个表参数");
    }
    const sol::object arg0 = args[0];
    if (arg0.get_type() != sol::type::table) {
      return register_error(L, "register_library 需要一个表参数");
    }
    const sol::table spec = arg0.as<sol::table>();

    const sol::object id_obj = spec.get<sol::object>("id");
    if (id_obj.get_type() != sol::type::string) {
      return register_error(L, "register_library.id 必须是字符串");
    }
    const std::string library_id = id_obj.as<std::string>();
    if (library_id.empty()) {
      return register_error(L, "register_library.id 不能为空");
    }
    if (reserved.count(library_id) != 0) {
      return register_error(L, "库 id 与配置库冲突: " + library_id);
    }
    for (const auto &pending : raw->pending) {
      if (pending.library_id == library_id) {
        return register_error(L, "重复的库 id: " + library_id);
      }
    }

    std::string display_name = library_id;
    const sol::object display_obj = spec.get<sol::object>("display_name");
    if (display_obj.get_type() == sol::type::string) {
      display_name = display_obj.as<std::string>();
    } else if (display_obj.get_type() != sol::type::lua_nil) {
      return register_error(L, "register_library.display_name 必须是字符串");
    }

    bool has_catalog_read = false;
    bool has_playlist_read = false;
    bool has_playlist_write = false;
    bool has_stream_resolve = false;
    bool has_artwork_read = false;
    bool has_lyrics_read = false;
    bool has_info_read = false;
    bool has_search = false;
    const sol::object caps_obj = spec.get<sol::object>("capabilities");
    if (caps_obj.get_type() == sol::type::lua_nil) {
      // 未声明能力：允许，稍后告警。
    } else if (caps_obj.get_type() != sol::type::table) {
      return register_error(L, "register_library.capabilities 必须是数组");
    } else {
      const sol::table caps = caps_obj.as<sol::table>();
      const lua_Integer count = static_cast<lua_Integer>(caps.size());
      for (lua_Integer i = 1; i <= count; ++i) {
        const sol::object item = caps.get<sol::object>(i);
        if (item.get_type() != sol::type::string) {
          return register_error(L, "capabilities 的元素必须是字符串");
        }
        const std::string capability = item.as<std::string>();
        const std::optional<media_library::CapabilityId> parsed =
            media_library::parse_capability(capability);
        if (!parsed) {
          return register_error(L, "未知能力 '" + capability + "'");
        }
        switch (*parsed) {
        case media_library::CapabilityId::CatalogRead:
          has_catalog_read = true;
          break;
        case media_library::CapabilityId::PlaylistRead:
          has_playlist_read = true;
          break;
        case media_library::CapabilityId::PlaylistWrite:
          has_playlist_write = true;
          break;
        case media_library::CapabilityId::StreamResolve:
          has_stream_resolve = true;
          break;
        case media_library::CapabilityId::ArtworkRead:
          has_artwork_read = true;
          break;
        case media_library::CapabilityId::LyricsRead:
          has_lyrics_read = true;
          break;
        case media_library::CapabilityId::InfoRead:
          has_info_read = true;
          break;
        case media_library::CapabilityId::Search:
          has_search = true;
          break;
        default:
          return register_error(L, "未知能力 '" + capability + "'");
        }
      }
    }

    auto callbacks = std::make_shared<LuaLibrary::Callbacks>();
    if (has_catalog_read) {
      sol::main_protected_function *refs[] = {
          &callbacks->get_tracks, &callbacks->get_album,
          &callbacks->get_artist, &callbacks->list_album_tracks,
          &callbacks->list_artist_albums};
      for (std::size_t i = 0;
           i < sizeof(kCatalogFunctions) / sizeof(kCatalogFunctions[0]); ++i) {
        const sol::object fn = spec.get<sol::object>(kCatalogFunctions[i]);
        if (fn.get_type() != sol::type::function) {
          // 已存入的回调由 callbacks 析构时释放（此时 lua_State 仍有效）。
          return register_error(
              L, "能力 catalog_read 需要函数 " +
                     std::string(kCatalogFunctions[i]));
        }
        *refs[i] = sol::main_protected_function(fn);
      }
    }
    if (has_playlist_read) {
      sol::main_protected_function *refs[] = {&callbacks->list_playlists,
                                              &callbacks->get_playlist};
      for (std::size_t i = 0;
           i < sizeof(kPlaylistFunctions) / sizeof(kPlaylistFunctions[0]);
           ++i) {
        const sol::object fn = spec.get<sol::object>(kPlaylistFunctions[i]);
        if (fn.get_type() != sol::type::function) {
          return register_error(
              L, "能力 playlist_read 需要函数 " +
                     std::string(kPlaylistFunctions[i]));
        }
        *refs[i] = sol::main_protected_function(fn);
      }
    }
    if (has_playlist_write) {
      sol::main_protected_function *refs[] = {
          &callbacks->create_playlist, &callbacks->rename_playlist,
          &callbacks->update_description, &callbacks->delete_playlist,
          &callbacks->add_tracks, &callbacks->remove_tracks,
          &callbacks->move_track, &callbacks->clear_playlist};
      for (std::size_t i = 0;
           i < sizeof(kPlaylistWriterFunctions) /
                   sizeof(kPlaylistWriterFunctions[0]);
           ++i) {
        const sol::object fn =
            spec.get<sol::object>(kPlaylistWriterFunctions[i]);
        if (fn.get_type() != sol::type::function) {
          return register_error(
              L, "能力 playlist_write 需要函数 " +
                     std::string(kPlaylistWriterFunctions[i]));
        }
        *refs[i] = sol::main_protected_function(fn);
      }
    }
    if (has_stream_resolve) {
      sol::main_protected_function *refs[] = {&callbacks->resolve_playback};
      for (std::size_t i = 0;
           i < sizeof(kStreamFunctions) / sizeof(kStreamFunctions[0]);
           ++i) {
        const sol::object fn = spec.get<sol::object>(kStreamFunctions[i]);
        if (fn.get_type() != sol::type::function) {
          return register_error(
              L, "能力 stream_resolve 需要函数 " +
                     std::string(kStreamFunctions[i]));
        }
        *refs[i] = sol::main_protected_function(fn);
      }
    }
    if (has_artwork_read) {
      sol::main_protected_function *refs[] = {&callbacks->get_artwork,
                                              &callbacks->artwork_location};
      for (std::size_t i = 0;
           i < sizeof(kArtworkFunctions) / sizeof(kArtworkFunctions[0]); ++i) {
        const sol::object fn = spec.get<sol::object>(kArtworkFunctions[i]);
        if (fn.get_type() != sol::type::function) {
          return register_error(
              L, "能力 artwork_read 需要函数 " +
                     std::string(kArtworkFunctions[i]));
        }
        *refs[i] = sol::main_protected_function(fn);
      }
    }
    if (has_lyrics_read) {
      sol::main_protected_function *refs[] = {&callbacks->get_lyrics};
      for (std::size_t i = 0;
           i < sizeof(kLyricsFunctions) / sizeof(kLyricsFunctions[0]); ++i) {
        const sol::object fn = spec.get<sol::object>(kLyricsFunctions[i]);
        if (fn.get_type() != sol::type::function) {
          return register_error(
              L, "能力 lyrics_read 需要函数 " +
                     std::string(kLyricsFunctions[i]));
        }
        *refs[i] = sol::main_protected_function(fn);
      }
    }
    if (has_info_read) {
      sol::main_protected_function *refs[] = {&callbacks->get_album_info,
                                              &callbacks->get_artist_info};
      for (std::size_t i = 0;
           i < sizeof(kInfoFunctions) / sizeof(kInfoFunctions[0]); ++i) {
        const sol::object fn = spec.get<sol::object>(kInfoFunctions[i]);
        if (fn.get_type() != sol::type::function) {
          return register_error(
              L, "能力 info_read 需要函数 " +
                     std::string(kInfoFunctions[i]));
        }
        *refs[i] = sol::main_protected_function(fn);
      }
    }
    if (has_search) {
      sol::main_protected_function *refs[] = {&callbacks->search};
      for (std::size_t i = 0;
           i < sizeof(kSearchFunctions) / sizeof(kSearchFunctions[0]); ++i) {
        const sol::object fn = spec.get<sol::object>(kSearchFunctions[i]);
        if (fn.get_type() != sol::type::function) {
          return register_error(
              L, "能力 search 需要函数 " +
                     std::string(kSearchFunctions[i]));
        }
        *refs[i] = sol::main_protected_function(fn);
      }
    }
    if (!has_catalog_read && !has_playlist_read && !has_playlist_write &&
        !has_stream_resolve && !has_artwork_read && !has_lyrics_read &&
        !has_info_read && !has_search) {
      std::cerr << "[plugin:" << raw->plugin_id << "] [warn] library '"
                << library_id << "' 没有声明任何能力\n";
    }

    // 可选数字优先级：{ aspect = number }。校验失败直接拒绝注册，
    // 已暂存的回调由 callbacks 析构时释放。
    std::map<std::string, std::int32_t> priorities;
    const sol::object priorities_obj = spec.get<sol::object>("priorities");
    if (priorities_obj.get_type() == sol::type::lua_nil) {
      // 可省略。
    } else if (priorities_obj.get_type() != sol::type::table) {
      return register_error(L, "register_library.priorities 必须是表");
    } else {
      const sol::table entries = priorities_obj.as<sol::table>();
      for (const auto &entry : entries) {
        const sol::object key = entry.first;
        if (key.get_type() != sol::type::string) {
          return register_error(
              L, "register_library.priorities 的 key 必须是 aspect 字符串");
        }
        const std::string aspect = key.as<std::string>();
        if (!config::known_library_aspect(aspect)) {
          return register_error(L, "priorities 含未知 aspect: " + aspect);
        }
        bool supported = false;
        if (aspect == "metadata") {
          supported = has_catalog_read;
        } else if (aspect == "lyrics") {
          supported = has_lyrics_read;
        } else if (aspect == "stream") {
          supported = has_stream_resolve;
        } else if (aspect == "artwork") {
          supported = has_artwork_read;
        } else if (aspect == "search") {
          supported = has_search;
        }
        if (!supported) {
          return register_error(L, "priorities." + aspect +
                                         " 需要声明对应能力");
        }
        const sol::object value = entry.second;
        if (!sol::utility::is_integer(value)) {
          return register_error(
              L, "priorities." + aspect + " 必须是整数");
        }
        const lua_Integer number = value.as<lua_Integer>();
        if (number < 0 || number > config::kMaxLibraryPriority) {
          return register_error(
              L, "priorities." + aspect + " 超出范围 (0-" +
                     std::to_string(config::kMaxLibraryPriority) + ")");
        }
        priorities[aspect] = static_cast<std::int32_t>(number);
      }
    }

    media_library::CapabilitySet capabilities;
    if (has_catalog_read) {
      media_library::CapabilityState capability;
      capability.id = media_library::CapabilityId::CatalogRead;
      capability.supported = true;
      capability.available = true;
      capabilities.items.push_back(capability);
    }
    if (has_playlist_read) {
      media_library::CapabilityState capability;
      capability.id = media_library::CapabilityId::PlaylistRead;
      capability.supported = true;
      capability.available = true;
      capabilities.items.push_back(capability);
    }
    if (has_playlist_write) {
      media_library::CapabilityState capability;
      capability.id = media_library::CapabilityId::PlaylistWrite;
      capability.supported = true;
      capability.available = true;
      capabilities.items.push_back(capability);
    }
    if (has_stream_resolve) {
      media_library::CapabilityState capability;
      capability.id = media_library::CapabilityId::StreamResolve;
      capability.supported = true;
      capability.available = true;
      capabilities.items.push_back(capability);
    }
    if (has_artwork_read) {
      media_library::CapabilityState capability;
      capability.id = media_library::CapabilityId::ArtworkRead;
      capability.supported = true;
      capability.available = true;
      capabilities.items.push_back(capability);
    }
    if (has_lyrics_read) {
      media_library::CapabilityState capability;
      capability.id = media_library::CapabilityId::LyricsRead;
      capability.supported = true;
      capability.available = true;
      capabilities.items.push_back(capability);
    }
    if (has_info_read) {
      media_library::CapabilityState capability;
      capability.id = media_library::CapabilityId::InfoRead;
      capability.supported = true;
      capability.available = true;
      capabilities.items.push_back(capability);
    }
    if (has_search) {
      media_library::CapabilityState capability;
      capability.id = media_library::CapabilityId::Search;
      capability.supported = true;
      capability.available = true;
      capabilities.items.push_back(capability);
    }

    auto instance = std::make_shared<LuaLibrary>(
        library_id, display_name, std::move(capabilities), raw->executor,
        std::move(callbacks));
    raw->pending.push_back(PendingLibrary{library_id, display_name,
                                          std::move(priorities),
                                          std::move(instance)});
    sol::variadic_results out;
    out.push_back(sol::make_object(L, true));
    return out;
  };
  return Status::success();
}

Status MediaLibraryModule::commit(const PluginModuleContext &ctx) {
  PluginState *state = nullptr;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = states_.find(ctx.plugin_id);
    if (it == states_.end()) {
      return Status::failure(media_library::Error::make(
          media_library::ErrorCode::Internal,
          "missing plugin state: " + ctx.plugin_id));
    }
    state = it->second.get();
  }

  if (state->committed) {
    return Status::failure(media_library::Error::make(
        media_library::ErrorCode::Internal,
        "plugin already committed: " + ctx.plugin_id));
  }
  if (state->pending.empty()) {
    state->committed = true;
    if (state->image_cache) {
      state->image_cache->set_libraries({});
    }
    return Status::success();
  }
  if (!registry_) {
    return Status::failure(media_library::Error::make(
        media_library::ErrorCode::ProviderUnavailable,
        "library registry is not configured"));
  }

  for (const auto &library : state->pending) {
    if (registry_->find(library.library_id).has_value()) {
      return Status::failure(media_library::Error::make(
          media_library::ErrorCode::Conflict,
          "库 id 已注册: " + library.library_id));
    }
  }

  std::vector<std::string> added;
  for (const auto &library : state->pending) {
    media_library::LibraryRegistration registration;
    registration.library_id = library.library_id;
    registration.display_name = library.display_name;
    registration.platform = media_library::PlatformKind::Lua;
    registration.enabled = true;

    const Status status = registry_->add(library.instance, registration);
    if (!status.ok()) {
      for (auto it = added.rbegin(); it != added.rend(); ++it) {
        registry_->remove(*it);
      }
      if (priorities_ != nullptr) {
        for (const std::string &library_id : added) {
          priorities_->remove_plugin(library_id);
        }
      }
      return Status::failure(media_library::Error::make(
          status.error().code, "注册库 '" + library.library_id +
                                   "' 失败: " + status.error().message));
    }
    added.push_back(library.library_id);
    // 注册成功后才写入运行期优先级表。
    if (priorities_ != nullptr) {
      for (const auto &priority : library.priorities) {
        priorities_->set_plugin(priority.first, library.library_id,
                                priority.second);
      }
    }
  }
  state->committed = true;
  if (state->image_cache) {
    std::vector<std::string> library_ids;
    library_ids.reserve(state->pending.size());
    for (const auto &library : state->pending) {
      library_ids.push_back(library.library_id);
    }
    state->image_cache->set_libraries(library_ids);
  }
  return Status::success();
}

void MediaLibraryModule::discard(const PluginModuleContext &ctx) noexcept {
  PluginState *state = nullptr;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = states_.find(ctx.plugin_id);
    if (it == states_.end()) {
      return;
    }
    state = it->second.get();
  }
  if (state->image_cache) {
    state->image_cache->close();
  }
  if (state->committed && registry_) {
    for (const auto &library : state->pending) {
      registry_->remove(library.library_id);
    }
  }
  if (state->committed) {
    for (const auto &library : state->pending) {
      forget_priorities(library);
    }
  }
  for (const auto &library : state->pending) {
    if (library.instance) {
      library.instance->release_callbacks();
    }
  }
  state->pending.clear();
  state->committed = false;
}

void MediaLibraryModule::close() noexcept {
  std::vector<std::shared_ptr<MediaImageCacheState>> image_states;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto &entry : states_) {
      if (entry.second->image_cache) {
        image_states.push_back(entry.second->image_cache);
      }
      if (!entry.second->committed) {
        continue;
      }
      for (const auto &library : entry.second->pending) {
        forget_priorities(library);
      }
    }
    states_.clear();
    registry_.reset();
  }
  for (const auto &state : image_states) {
    state->close();
  }
  if (image_pool_) {
    image_pool_->stop();
  }
  if (image_byte_pool_) {
    image_byte_pool_->stop();
  }
}

void MediaLibraryModule::forget_priorities(
    const PendingLibrary &library) noexcept {
  if (priorities_ == nullptr) {
    return;
  }
  priorities_->remove_plugin(library.library_id);
}

} // namespace musicd::plugin
