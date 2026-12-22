#include "plugin/metadata/metadata_module.h"

#include "core/error.h"
#include "core/task_pool.h"
#include "io/byte_io.h"
#include "media/metadata.h"
#include "media/stream_metadata.h"
#include "plugin/byte_io.h"

#include <sol/sol.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <utility>
#include <vector>

namespace musicd::plugin {
namespace {

constexpr const char *kScanMeta = "musicd.metadata.scan";

Error provider_unavailable(std::string message) {
  Error error =
      Error::make(ErrorCode::ProviderUnavailable, std::move(message));
  error.retryable = true;
  return error;
}

Error cancelled_error() {
  return Error::make(ErrorCode::Cancelled, "扫描已取消");
}

int push_error(lua_State *L, const Error &error) {
  sol::state_view view(L);
  sol::table table = view.create_table(0, 3);
  table["code"] = std::string(error_code_name(error.code));
  table["message"] = error.message;
  table["retryable"] = error.retryable;
  sol::stack::push(L, sol::lua_nil);
  sol::stack::push(L, table);
  return 2;
}

sol::variadic_results error_results(sol::state_view view, const Error &error) {
  int n = push_error(view.lua_state(), error);
  sol::variadic_results out;
  if (n == 2) {
    sol::object table = sol::stack::pop<sol::object>(view.lua_state());
    sol::object nil = sol::stack::pop<sol::object>(view.lua_state());
    out.push_back(nil);
    out.push_back(table);
  }
  return out;
}

sol::variadic_results error_results(sol::state_view view, ErrorCode code,
                                    std::string message, bool retryable = false) {
  Error error = Error::make(code, std::move(message));
  error.retryable = retryable;
  return error_results(view, error);
}

sol::table string_array_table(sol::state_view view,
                              const std::vector<std::string> &values) {
  sol::table out = view.create_table(values.size(), 0);
  lua_Integer index = 1;
  for (const auto &value : values) {
    out[index++] = value;
  }
  return out;
}

sol::table metadata_table(sol::state_view view,
                          const metadata::TrackMeta &meta) {
  sol::table out = view.create_table(0, 16);
  out["title"] = meta.title;
  out["artist"] = meta.artist;
  out["artists"] = string_array_table(view, meta.artists);
  out["album"] = meta.album;
  out["album_artists"] = string_array_table(view, meta.album_artists);
  out["year"] = static_cast<lua_Integer>(meta.year);
  out["genre"] = meta.genre;
  out["track_no"] = static_cast<lua_Integer>(meta.track_no);
  out["disc_no"] = static_cast<lua_Integer>(meta.disc_no);
  out["duration_ms"] = static_cast<lua_Integer>(meta.duration_ms);
  out["bitrate"] = static_cast<lua_Integer>(meta.bitrate);
  out["sample_rate"] = static_cast<lua_Integer>(meta.sample_rate);
  out["channels"] = static_cast<lua_Integer>(meta.channels);
  out["format"] = meta.format;
  out["size_bytes"] = static_cast<lua_Integer>(meta.size_bytes);
  out["lyrics"] = meta.lyrics;
  return out;
}

} // namespace

struct MetadataModule::Impl {
  struct PendingScan;

  struct PluginState {
    std::string plugin_id;
    std::shared_ptr<PluginExecutor> executor;
    std::mutex mutex;
    bool closed = false;
    std::size_t inflight = 0;
    std::size_t max_pending = 16;
    std::vector<std::weak_ptr<PendingScan>> scans;
  };

  struct ScanOutcome {
    bool ok = false;
    metadata::TrackMeta meta;
    Error error;
  };

  struct PendingScan final : PluginAwaitable {
    PendingScan(std::shared_ptr<PluginExecutor> executor,
                std::function<void()> on_finish,
                std::shared_ptr<io::IByteReader> reader)
        : executor_(std::move(executor)), on_finish_(std::move(on_finish)),
          reader_(std::move(reader)) {}

    const std::shared_ptr<PluginExecutor> &executor() const {
      return executor_;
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

    bool complete(ScanOutcome outcome) {
      std::function<void()> on_finish;
      std::shared_ptr<io::IByteReader> reader;
      bool accepted = false;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (resolved_ || cancelled_.load(std::memory_order_acquire)) {
          reader = std::move(reader_);
        } else {
          result_ok_ = outcome.ok;
          if (outcome.ok) {
            meta_ = std::move(outcome.meta);
          } else {
            if (outcome.error.code == ErrorCode::Internal &&
                outcome.error.message.empty()) {
              outcome.error.message = "元数据扫描失败";
            }
            error_ = std::move(outcome.error);
          }
          resolved_ = true;
          ready_.store(true, std::memory_order_release);
          if (!on_finish_called_) {
            on_finish_called_ = true;
            on_finish = std::move(on_finish_);
          }
          reader = std::move(reader_);
          accepted = true;
        }
      }
      if (reader) {
        try {
          reader->abort();
        } catch (...) {
        }
        reader.reset();
      }
      if (on_finish) {
        try {
          on_finish();
        } catch (...) {
        }
      }
      if (accepted) {
        wake();
      }
      return accepted;
    }

    void succeed(metadata::TrackMeta meta) {
      ScanOutcome outcome;
      outcome.ok = true;
      outcome.meta = std::move(meta);
      try {
        complete(std::move(outcome));
      } catch (...) {
      }
    }

    void fail(Error error) {
      ScanOutcome outcome;
      outcome.ok = false;
      outcome.error = std::move(error);
      try {
        complete(std::move(outcome));
      } catch (...) {
      }
    }

    void fail(ErrorCode code, std::string message, bool retryable) {
      Error error = Error::make(code, std::move(message));
      error.retryable = retryable;
      fail(std::move(error));
    }

    void cancel() noexcept override {
      try {
        std::shared_ptr<io::IByteReader> reader;
        std::function<void()> on_finish;
        bool notify = false;
        {
          std::lock_guard<std::mutex> lock(mutex_);
          if (taken_) {
            return;
          }
          cancelled_.store(true, std::memory_order_release);
          reader = std::move(reader_);
          if (!resolved_) {
            result_ok_ = false;
            error_ = cancelled_error();
            resolved_ = true;
            ready_.store(true, std::memory_order_release);
            if (!on_finish_called_) {
              on_finish_called_ = true;
              on_finish = std::move(on_finish_);
            }
            notify = true;
          } else {
            result_ok_ = false;
            error_ = cancelled_error();
            notify = true;
          }
        }
        if (reader) {
          try {
            reader->abort();
          } catch (...) {
          }
          reader.reset();
        }
        if (on_finish) {
          try {
            on_finish();
          } catch (...) {
          }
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
      metadata::TrackMeta meta;
      Error error;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        awaiting_.store(false, std::memory_order_release);
        if (!resolved_) {
          error = Error::make(ErrorCode::Internal, "扫描尚未完成");
        } else if (taken_) {
          error = Error::make(ErrorCode::InvalidRequest, "扫描结果已被取走");
        } else if (!result_ok_) {
          taken_ = true;
          error = error_;
        } else {
          taken_ = true;
          ok = true;
          meta = std::move(meta_);
        }
      }
      if (!ok) {
        return push_error(L, error);
      }
      try {
        sol::table result = metadata_table(view, meta);
        sol::stack::push(L, result);
        sol::stack::push(L, sol::lua_nil);
        return 2;
      } catch (...) {
        return push_error(L, Error::make(ErrorCode::Internal,
                                         "无法构造元数据结果表"));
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
    std::function<void()> on_finish_;
    std::shared_ptr<io::IByteReader> reader_;
    std::mutex mutex_;
    std::atomic<bool> ready_{false};
    std::atomic<bool> awaiting_{false};
    std::atomic<bool> cancelled_{false};
    bool resolved_ = false;
    bool result_ok_ = false;
    bool taken_ = false;
    bool on_finish_called_ = false;
    metadata::TrackMeta meta_;
    Error error_;
  };

  using ScanPtr = std::shared_ptr<PendingScan>;

  explicit Impl(Options options)
      : options_(options),
        scan_pool_(make_task_pool(TaskPoolOptions{
            options_.scan_threads, options_.scan_queue, std::nullopt})) {}

  ~Impl() { close(); }

  static ScanPtr *scan_at(lua_State *L, int index) {
    return static_cast<ScanPtr *>(luaL_testudata(L, index, kScanMeta));
  }

  void push_scan_handle(lua_State *L, ScanPtr pending) {
    void *memory = lua_newuserdatauv(L, sizeof(ScanPtr), 0);
    new (memory) ScanPtr(std::move(pending));
    sol::object metatable = sol::state_view(L).registry()[kScanMeta];
    sol::stack::push(L, metatable);
    lua_setmetatable(L, -2);
  }

  static int lua_scan_await(lua_State *L) {
    ScanPtr *slot = scan_at(L, 1);
    if (slot == nullptr || !*slot) {
      return push_error(L, Error::make(ErrorCode::Internal,
                                       "无效的元数据扫描句柄"));
    }
    PendingScan *pending = slot->get();
    if (!pending->mark_awaiting()) {
      return push_error(L, Error::make(ErrorCode::InvalidRequest,
                                       "该请求已在等待中"));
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
      return push_error(L, Error::make(ErrorCode::Internal,
                                       "无法等待元数据扫描结果"));
    }
    return count;
  }

  static int lua_scan_cancel(lua_State *L) {
    ScanPtr *slot = scan_at(L, 1);
    if (slot != nullptr && *slot) {
      (*slot)->cancel();
    }
    return 0;
  }

  static int lua_scan_gc(lua_State *L) {
    ScanPtr *slot = scan_at(L, 1);
    if (slot != nullptr) {
      if (*slot) {
        try {
          (*slot)->cancel();
        } catch (...) {
        }
      }
      std::destroy_at(slot);
    }
    return 0;
  }

  static void ensure_scan_metatable(sol::state_view view) {
    sol::table registry = view.registry();
    const sol::object existing = registry.get<sol::object>(kScanMeta);
    if (existing.get_type() == sol::type::table) {
      return;
    }
    sol::table metatable = view.create_table();
    metatable["await"] = &lua_scan_await;
    metatable["cancel"] = &lua_scan_cancel;
    metatable["__index"] = metatable;
    metatable["__gc"] = &lua_scan_gc;
    metatable["__metatable"] = std::string(kScanMeta);
    registry[kScanMeta] = metatable;
  }

  Status install(const PluginModuleContext &ctx) {
    sol::table host = ctx.host_table;
    if (!host.valid() || !ctx.executor) {
      return Status::failure(
          Error::make(ErrorCode::Internal, "无效的元数据模块上下文"));
    }
    auto state = std::make_shared<PluginState>();
    state->plugin_id = ctx.plugin_id;
    state->executor = ctx.executor;
    state->max_pending = options_.max_pending_per_plugin;
    {
      std::lock_guard<std::mutex> lock(states_mutex_);
      if (states_.find(ctx.plugin_id) != states_.end()) {
        return Status::failure(
            Error::make(ErrorCode::Internal, "该插件已安装 host.metadata"));
      }
      states_.emplace(ctx.plugin_id, state);
    }
    sol::state_view lua = ctx.lua;
    ensure_scan_metatable(lua);
    sol::table metadata_table_api = lua.create_table();
    metadata_table_api["scan"] =
        [this, state](sol::this_state ts,
                      sol::variadic_args args) -> sol::variadic_results {
      return lua_scan(ts.lua_state(), state, args);
    };
    host["metadata"] = metadata_table_api;
    return Status::success();
  }

  Status commit(const PluginModuleContext &) { return Status::success(); }

  static void cancel_state(PluginState &state) {
    std::vector<std::weak_ptr<PendingScan>> scans;
    {
      std::lock_guard<std::mutex> lock(state.mutex);
      state.closed = true;
      scans.swap(state.scans);
    }
    for (const auto &weak : scans) {
      if (auto pending = weak.lock()) {
        pending->cancel();
      }
    }
  }

  void discard(const PluginModuleContext &ctx) noexcept {
    try {
      std::shared_ptr<PluginState> state;
      {
        std::lock_guard<std::mutex> lock(states_mutex_);
        const auto it = states_.find(ctx.plugin_id);
        if (it != states_.end()) {
          state = std::move(it->second);
          states_.erase(it);
        }
      }
      if (state) {
        cancel_state(*state);
      }
      cleanup_byte_io(ctx.lua);
    } catch (...) {
    }
  }

  void close() noexcept {
    try {
      std::vector<std::shared_ptr<PluginState>> states;
      {
        std::lock_guard<std::mutex> lock(states_mutex_);
        for (auto &entry : states_) {
          states.push_back(std::move(entry.second));
        }
        states_.clear();
      }
      for (auto &state : states) {
        cancel_state(*state);
      }
      if (scan_pool_) {
        scan_pool_->stop();
      }
    } catch (...) {
    }
  }

  void execute_scan(ScanPtr pending,
                    std::shared_ptr<io::IByteReader> reader) {
    Result<metadata::TrackMeta> result =
        Result<metadata::TrackMeta>::failure(
            Error::make(ErrorCode::Internal, "元数据扫描失败"));
    try {
      if (!pending->is_cancelled() && reader) {
        auto *meta_iface = io::as_stream_metadata(reader.get());
        auto *seek_iface = io::as_seekable(reader.get());
        if (meta_iface == nullptr || seek_iface == nullptr) {
          result = Result<metadata::TrackMeta>::failure(
              Error::make(ErrorCode::Unsupported, "流不支持元数据扫描"));
        } else {
          std::weak_ptr<PendingScan> weak = pending;
          auto is_cancelled = [weak]() {
            if (auto locked = weak.lock()) {
              return locked->is_cancelled();
            }
            return true;
          };
          result = media::stream_metadata::scan(*reader, *seek_iface,
                                                *meta_iface, is_cancelled);
        }
      }
    } catch (const std::exception &exc) {
      result = Result<metadata::TrackMeta>::failure(
          Error::make(ErrorCode::Internal,
                      std::string("元数据扫描异常: ") + exc.what()));
    } catch (...) {
      result = Result<metadata::TrackMeta>::failure(
          Error::make(ErrorCode::Internal, "元数据扫描异常"));
    }
    if (pending->is_cancelled()) {
      pending->fail(cancelled_error());
      return;
    }
    if (result.ok()) {
      pending->succeed(std::move(result).value());
    } else {
      pending->fail(result.error());
    }
  }

  sol::variadic_results lua_scan(lua_State *L,
                                 const std::shared_ptr<PluginState> &state,
                                 const sol::variadic_args &args) {
    sol::state_view view(L);
    if (!state) {
      return error_results(view, ErrorCode::Internal, "缺少插件元数据状态");
    }
    if (args.size() != 1) {
      return error_results(view, ErrorCode::InvalidRequest,
                           "metadata.scan 需要且只接受一个 reader 参数");
    }
    const sol::object handle = args[0];

    Result<std::unique_ptr<io::IByteReader>> taken =
        take_scannable_byte_reader(handle);
    if (!taken.ok()) {
      return error_results(view, taken.error());
    }
    std::shared_ptr<io::IByteReader> reader(std::move(taken).value());
    if (!reader) {
      return error_results(view, ErrorCode::InvalidRequest,
                           "读取流句柄无效");
    }

    bool accepted = false;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (!state->closed && state->executor && state->executor->alive() &&
          state->inflight < state->max_pending) {
        ++state->inflight;
        accepted = true;
      }
    }

    ScanPtr pending;
    if (!accepted) {
      try {
        reader->abort();
      } catch (...) {
      }
      pending = std::make_shared<PendingScan>(state->executor, nullptr,
                                              nullptr);
      pending->fail(provider_unavailable(
          "扫描请求已达上限或元数据模块已停止"));
    } else {
      std::weak_ptr<PluginState> weak_state = state;
      auto on_finish = [weak_state]() {
        if (auto locked = weak_state.lock()) {
          std::lock_guard<std::mutex> lock(locked->mutex);
          if (locked->inflight > 0) {
            --locked->inflight;
          }
        }
      };
      pending = std::make_shared<PendingScan>(
          state->executor, std::move(on_finish), reader);
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->scans.erase(
            std::remove_if(state->scans.begin(), state->scans.end(),
                           [](const std::weak_ptr<PendingScan> &weak) {
                             return weak.expired();
                           }),
            state->scans.end());
        state->scans.push_back(pending);
      }
      SubmitOutcome submitted = SubmitOutcome::Stopping;
      try {
        submitted = scan_pool_->submit(
            [this, pending, reader](RequestCancel &) mutable {
              try {
                execute_scan(pending, std::move(reader));
              } catch (...) {
                pending->fail(ErrorCode::Internal, "元数据扫描失败", false);
              }
            });
      } catch (...) {
        submitted = SubmitOutcome::Stopping;
      }
      if (submitted != SubmitOutcome::Accepted) {
        try {
          pending->fail(provider_unavailable(
              submitted == SubmitOutcome::QueueFull
                  ? "元数据扫描队列已满"
                  : "元数据模块已停止"));
        } catch (...) {
        }
        // pending 持有 reader 并在失败完成时 abort/释放；这里只丢弃本地副本。
        reader.reset();
      }
    }

    if (state->executor) {
      state->executor->track(pending);
      std::weak_ptr<PendingScan> weak_pending = pending;
      state->executor->bind_coroutine_cleanup([weak_pending]() {
        if (auto locked = weak_pending.lock()) {
          locked->cancel();
        }
      });
    }
    push_scan_handle(L, std::move(pending));
    sol::variadic_results out;
    out.push_back(sol::stack::pop<sol::object>(L));
    return out;
  }

  Options options_;
  std::shared_ptr<ITaskPool> scan_pool_;
  std::mutex states_mutex_;
  std::map<std::string, std::shared_ptr<PluginState>> states_;
};

MetadataModule::MetadataModule()
    : MetadataModule(Options{}) {}

MetadataModule::MetadataModule(Options options)
    : impl_(std::make_unique<Impl>(options)) {}

MetadataModule::~MetadataModule() = default;

Status MetadataModule::install(const PluginModuleContext &ctx) {
  return impl_->install(ctx);
}
Status MetadataModule::commit(const PluginModuleContext &ctx) {
  return impl_->commit(ctx);
}
void MetadataModule::discard(const PluginModuleContext &ctx) noexcept {
  impl_->discard(ctx);
}
void MetadataModule::close() noexcept { impl_->close(); }

} // namespace musicd::plugin
