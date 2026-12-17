#include "plugin/media/lua_lyrics.h"

#include "lua_domain_convert.h"

#include <optional>
#include <string>
#include <utility>

namespace musicd::plugin {
namespace {

using namespace media_library;
using namespace lua_domain_convert;

constexpr const char *kCapability = "lyrics_read";

} // namespace

LuaLyrics::LuaLyrics(std::string library_id,
                     std::shared_ptr<PluginExecutor> executor,
                     LuaLibrary::CallbacksPtr callbacks)
    : library_id_(std::move(library_id)), executor_(std::move(executor)),
      callbacks_(std::move(callbacks)) {}

Error LuaLyrics::annotate(Error error) const {
  error.library_id = library_id_;
  error.capability = kCapability;
  return error;
}

Result<Lyrics> LuaLyrics::get_lyrics(const TrackRef &ref,
                                     const CallContext &ctx) {
  if (ctx.stopped()) {
    return Result<Lyrics>::failure(annotate(ctx.stop_error()));
  }
  if (ref.library_id != library_id_ || ref.entity_type != EntityType::Track ||
      ref.entity_id.empty()) {
    std::string invalid;
    invalid_ref(invalid, "get_lyrics");
    return Result<Lyrics>::failure(
        annotate(Error::make(ErrorCode::InvalidRequest, invalid)));
  }

  Lyrics lyrics;
  std::optional<Error> script_error;
  std::optional<Error> call_error;
  std::string error;
  const LuaCallStatus status = executor_->call_lua(
      [this, &ref, &ctx](sol::state_view lua) -> int {
        if (!callbacks_ || !callbacks_->get_lyrics.valid()) {
          return -1;
        }
        sol::stack::push(lua, callbacks_->get_lyrics);
        sol::stack::push(lua, make_ref_table(lua, ref));
        sol::stack::push(lua, make_ctx_table(lua, ctx));
        return 2;
      },
      [&ref, &lyrics, &script_error,
       &call_error](sol::state_view lua, int result_count,
                    std::string &read_error) {
        std::optional<sol::object> value;
        if (!read_call_result(lua, result_count, "get_lyrics", script_error,
                              value, read_error)) {
          call_error = Error::make(ErrorCode::InvalidRequest, read_error);
          return true;
        }
        if (script_error.has_value()) {
          return true;
        }
        if (!value.has_value() || value->get_type() != sol::type::table) {
          call_error = Error::make(ErrorCode::InvalidRequest,
                                   "get_lyrics 未返回结果表");
          return true;
        }
        if (!read_lyrics(*value, lyrics, read_error)) {
          call_error = Error::make(ErrorCode::InvalidRequest, read_error);
          return true;
        }
        lyrics.track = ref;
        return true;
      },
      [&ctx]() { return ctx.stopped(); }, error);

  if (status == LuaCallStatus::Stopped) {
    return Result<Lyrics>::failure(annotate(stopped_error(ctx)));
  }
  if (status == LuaCallStatus::Error) {
    return Result<Lyrics>::failure(annotate(Error::make(
        ErrorCode::Internal,
        error.empty() ? "Lua get_lyrics 调用失败" : error)));
  }
  if (script_error.has_value()) {
    return Result<Lyrics>::failure(annotate(*script_error));
  }
  if (call_error.has_value()) {
    return Result<Lyrics>::failure(annotate(*call_error));
  }
  return Result<Lyrics>::success(std::move(lyrics));
}

} // namespace musicd::plugin
