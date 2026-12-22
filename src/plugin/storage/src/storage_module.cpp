#include "plugin/storage/storage_module.h"

#include "core/error.h"
#include "core/request_cancel.h"
#include "core/task_pool.h"
#include "io/byte_io.h"
#include "plugin/byte_io.h"
#include "storage/storage_reader.h"

#include <sol/sol.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace musicd::plugin {
namespace {

constexpr const char *kOpenMeta = "musicd.storage.open";

std::string trim(std::string_view text) {
  std::size_t first = 0;
  while (first < text.size() &&
         std::isspace(static_cast<unsigned char>(text[first]))) {
    ++first;
  }
  std::size_t last = text.size();
  while (last > first &&
         std::isspace(static_cast<unsigned char>(text[last - 1]))) {
    --last;
  }
  return std::string(text.substr(first, last - first));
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

int reject(lua_State *L, ErrorCode code, std::string message,
           bool retryable = false) {
  Error error = Error::make(code, std::move(message));
  error.retryable = retryable;
  return push_error(L, error);
}

Error provider_unavailable(std::string message) {
  Error error =
      Error::make(ErrorCode::ProviderUnavailable, std::move(message));
  error.retryable = true;
  return error;
}

Error map_open_error(const Error &error) {
  if (error.code == ErrorCode::Cancelled) {
    return Error::make(ErrorCode::Cancelled, "存储打开已取消");
  }
  if (error.code == ErrorCode::ProviderUnavailable ||
      error.code == ErrorCode::Timeout ||
      error.code == ErrorCode::RateLimited) {
    Error out = Error::make(
        ErrorCode::ProviderUnavailable,
        error.message.empty() ? "存储服务不可用" : error.message);
    out.retryable = true;
    return out;
  }
  if (error.code == ErrorCode::InvalidRequest) {
    return Error::make(ErrorCode::InvalidRequest, error.message);
  }
  if (error.code == ErrorCode::Unsupported) {
    return Error::make(ErrorCode::Unsupported, error.message);
  }
  return Error::make(ErrorCode::Internal,
                     error.message.empty() ? "存储打开失败" : error.message);
}

} // namespace

struct StorageModule::Impl {
  struct PendingOpen;

  struct PluginState {
    Impl *owner = nullptr;
    std::string plugin_id;
    std::shared_ptr<PluginExecutor> executor;
    std::mutex mutex;
    bool closed = false;
    std::size_t inflight = 0;
    std::size_t max_pending = 32;
    std::weak_ptr<ITaskPool> read_pool;
    std::vector<std::weak_ptr<PendingOpen>> opens;
  };

  struct OpenOutcome {
    bool ok = false;
    std::unique_ptr<io::IByteReader> reader;
    Error error;
  };

  struct PendingOpen final : PluginAwaitable {
    PendingOpen(std::shared_ptr<PluginExecutor> executor,
                std::function<void()> on_finish, ByteIoSubmit reader_submit)
        : executor_(std::move(executor)), on_finish_(std::move(on_finish)),
          reader_submit_(std::move(reader_submit)),
          cancel_token_(std::make_shared<RequestCancel>()) {}

    const std::shared_ptr<PluginExecutor> &executor() const {
      return executor_;
    }

    const std::shared_ptr<RequestCancel> &cancel_token() const {
      return cancel_token_;
    }

    bool is_cancelled() const noexcept {
      return cancelled_.load(std::memory_order_acquire) ||
             cancel_token_->stopped();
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

    bool complete(OpenOutcome outcome) {
      std::unique_ptr<io::IByteReader> rejected_reader;
      std::function<void()> on_finish;
      bool accepted = false;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (resolved_ || cancelled_.load(std::memory_order_acquire)) {
          rejected_reader = std::move(outcome.reader);
        } else {
          if (outcome.ok && !outcome.reader) {
            outcome.ok = false;
            outcome.error =
                Error::make(ErrorCode::Internal, "存储打开未返回读取流");
          }
          result_ok_ = outcome.ok;
          if (outcome.ok) {
            reader_ = std::move(outcome.reader);
          } else {
            if (outcome.error.code == ErrorCode::Internal &&
                outcome.error.message.empty()) {
              outcome.error.message = "存储打开失败";
            }
            error_ = std::move(outcome.error);
          }
          resolved_ = true;
          ready_.store(true, std::memory_order_release);
          if (!on_finish_called_) {
            on_finish_called_ = true;
            on_finish = std::move(on_finish_);
          }
          accepted = true;
        }
      }
      if (rejected_reader) {
        try {
          rejected_reader->abort();
        } catch (...) {
        }
        rejected_reader.reset();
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

    void succeed(std::unique_ptr<io::IByteReader> reader) {
      OpenOutcome outcome;
      outcome.ok = true;
      outcome.reader = std::move(reader);
      try {
        complete(std::move(outcome));
      } catch (...) {
        if (outcome.reader) {
          try {
            outcome.reader->abort();
          } catch (...) {
          }
        }
      }
    }

    void fail(Error error) {
      OpenOutcome outcome;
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
        std::unique_ptr<io::IByteReader> to_abort;
        std::function<void()> on_finish;
        bool notify = false;
        {
          std::lock_guard<std::mutex> lock(mutex_);
          if (taken_) {
            return;
          }
          const bool was_resolved = resolved_;
          cancelled_.store(true, std::memory_order_release);
          cancel_token_->cancel(StopReason::ClientGone);
          if (!was_resolved) {
            result_ok_ = false;
            error_ = Error::make(ErrorCode::Cancelled, "存储打开已取消");
            resolved_ = true;
            ready_.store(true, std::memory_order_release);
            if (!on_finish_called_) {
              on_finish_called_ = true;
              on_finish = std::move(on_finish_);
            }
            notify = true;
          } else {
            if (result_ok_) {
              result_ok_ = false;
              to_abort = std::move(reader_);
            }
            error_ = Error::make(ErrorCode::Cancelled, "存储打开已取消");
            notify = true;
          }
        }
        if (to_abort) {
          try {
            to_abort->abort();
          } catch (...) {
          }
          to_abort.reset();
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
      std::unique_ptr<io::IByteReader> reader;
      Error error;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        awaiting_.store(false, std::memory_order_release);
        if (!resolved_) {
          error = Error::make(ErrorCode::Internal, "存储打开尚未完成");
        } else if (taken_) {
          error = Error::make(ErrorCode::InvalidRequest, "结果已被取走");
        } else if (!result_ok_) {
          taken_ = true;
          error = error_;
        } else {
          taken_ = true;
          ok = true;
          reader = std::move(reader_);
        }
      }
      if (!ok) {
        return push_error(L, error);
      }
      try {
        sol::object reader_object =
            wrap_byte_reader(view, executor_, std::move(reader),
                             reader_submit_, map_open_error);
        sol::stack::push(L, reader_object);
        sol::stack::push(L, sol::lua_nil);
        return 2;
      } catch (const std::exception &exc) {
        return reject(L, ErrorCode::Internal,
                      std::string("无法创建读取流句柄: ") + exc.what());
      } catch (...) {
        return reject(L, ErrorCode::Internal, "无法创建读取流句柄");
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
    ByteIoSubmit reader_submit_;
    std::shared_ptr<RequestCancel> cancel_token_;
    std::mutex mutex_;
    std::atomic<bool> ready_{false};
    std::atomic<bool> awaiting_{false};
    std::atomic<bool> cancelled_{false};
    bool resolved_ = false;
    bool result_ok_ = false;
    bool taken_ = false;
    bool on_finish_called_ = false;
    std::unique_ptr<io::IByteReader> reader_;
    Error error_;
  };

  using OpenPtr = std::shared_ptr<PendingOpen>;

  Impl(std::shared_ptr<storage::IStorageReader> storage, Options options)
      : storage_(std::move(storage)), options_(options),
        open_pool_(make_task_pool(TaskPoolOptions{
            options_.open_threads, options_.open_queue, std::nullopt})),
        read_pool_(make_task_pool(TaskPoolOptions{
            options_.reader_threads, options_.reader_queue, std::nullopt})) {}

  ~Impl() { close(); }

  static OpenPtr *open_at(lua_State *L, int index) {
    return static_cast<OpenPtr *>(luaL_testudata(L, index, kOpenMeta));
  }

  void push_open_handle(lua_State *L, OpenPtr pending) {
    void *memory = lua_newuserdatauv(L, sizeof(OpenPtr), 0);
    new (memory) OpenPtr(std::move(pending));
    sol::object metatable = sol::state_view(L).registry()[kOpenMeta];
    sol::stack::push(L, metatable);
    lua_setmetatable(L, -2);
  }

  static int lua_open_await(lua_State *L) {
    OpenPtr *slot = open_at(L, 1);
    if (slot == nullptr || !*slot) {
      return reject(L, ErrorCode::Internal, "无效的存储打开句柄");
    }
    PendingOpen *pending = slot->get();
    if (!pending->mark_awaiting()) {
      return reject(L, ErrorCode::InvalidRequest, "该请求已在等待中");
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
      return reject(L, ErrorCode::Internal, "无法等待存储打开结果");
    }
    return count;
  }

  static int lua_open_cancel(lua_State *L) {
    OpenPtr *slot = open_at(L, 1);
    if (slot != nullptr && *slot) {
      (*slot)->cancel();
    }
    return 0;
  }

  static int lua_open_gc(lua_State *L) {
    OpenPtr *slot = open_at(L, 1);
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

  static void ensure_open_metatable(sol::state_view view) {
    sol::table registry = view.registry();
    const sol::object existing = registry.get<sol::object>(kOpenMeta);
    if (existing.get_type() == sol::type::table) {
      return;
    }
    sol::table metatable = view.create_table();
    metatable["await"] = &lua_open_await;
    metatable["cancel"] = &lua_open_cancel;
    metatable["__index"] = metatable;
    metatable["__gc"] = &lua_open_gc;
    metatable["__metatable"] = std::string(kOpenMeta);
    registry[kOpenMeta] = metatable;
  }

  ByteIoSubmit make_reader_submit(const std::shared_ptr<PluginState> &state) {
    std::weak_ptr<PluginState> weak_state = state;
    std::weak_ptr<ITaskPool> weak_pool = read_pool_;
    return [weak_state, weak_pool](std::function<void()> task) -> bool {
      auto locked = weak_state.lock();
      if (!locked) {
        return false;
      }
      {
        std::lock_guard<std::mutex> lock(locked->mutex);
        if (locked->closed || !locked->executor ||
            !locked->executor->alive()) {
          return false;
        }
      }
      auto pool = weak_pool.lock();
      if (!pool) {
        return false;
      }
      try {
        const SubmitOutcome outcome = pool->submit(
            [task = std::move(task)](RequestCancel &) mutable {
              if (task) {
                task();
              }
            });
        return outcome == SubmitOutcome::Accepted;
      } catch (...) {
        return false;
      }
    };
  }

  void execute_open(OpenPtr pending, std::string entity_id) {
    if (pending->is_cancelled()) {
      return;
    }
    Result<std::unique_ptr<io::IByteReader>> opened =
        Result<std::unique_ptr<io::IByteReader>>::failure(
            Error::make(ErrorCode::Internal, "存储打开失败"));
    try {
      storage::OpenOptions open_options;
      open_options.cancel = pending->cancel_token();
      opened = storage_->open(entity_id, open_options);
    } catch (const std::exception &exc) {
      if (!pending->is_cancelled()) {
        pending->fail(ErrorCode::Internal,
                      std::string("存储打开异常: ") + exc.what(), false);
      }
      return;
    } catch (...) {
      if (!pending->is_cancelled()) {
        pending->fail(ErrorCode::Internal, "存储打开异常", false);
      }
      return;
    }
    if (pending->is_cancelled()) {
      if (opened.ok() && opened.value()) {
        try {
          opened.value()->abort();
        } catch (...) {
        }
      }
      return;
    }
    if (!opened.ok()) {
      pending->fail(map_open_error(opened.error()));
      return;
    }
    std::unique_ptr<io::IByteReader> reader = std::move(opened).value();
    if (!reader) {
      pending->fail(ErrorCode::Internal, "存储未返回读取流", false);
      return;
    }
    auto *meta = io::as_stream_metadata(reader.get());
    auto *seekable = io::as_seekable(reader.get());
    if (meta == nullptr || seekable == nullptr) {
      try {
        reader->abort();
      } catch (...) {
      }
      pending->fail(ErrorCode::Unsupported,
                    "存储返回的流不支持 seek 或长度查询", false);
      return;
    }
    bool seekable_now = false;
    try {
      seekable_now = meta->info().seekable;
    } catch (const std::exception &exc) {
      try {
        reader->abort();
      } catch (...) {
      }
      pending->fail(ErrorCode::Internal,
                    std::string("读取存储流元信息失败: ") + exc.what(), false);
      return;
    } catch (...) {
      try {
        reader->abort();
      } catch (...) {
      }
      pending->fail(ErrorCode::Internal, "读取存储流元信息失败", false);
      return;
    }
    if (!seekable_now) {
      try {
        reader->abort();
      } catch (...) {
      }
      pending->fail(ErrorCode::Unsupported, "存储流不可 seek", false);
      return;
    }
    pending->succeed(std::move(reader));
  }

  static void cancel_state(PluginState &state) {
    std::vector<std::weak_ptr<PendingOpen>> opens;
    {
      std::lock_guard<std::mutex> lock(state.mutex);
      state.closed = true;
      opens.swap(state.opens);
    }
    for (const auto &weak : opens) {
      if (auto pending = weak.lock()) {
        pending->cancel();
      }
    }
  }

  Status install(const PluginModuleContext &ctx) {
    sol::table host = ctx.host_table;
    if (!host.valid() || !ctx.executor || !storage_) {
      return Status::failure(
          Error::make(ErrorCode::Internal, "无效的存储模块上下文"));
    }
    auto state = std::make_shared<PluginState>();
    state->owner = this;
    state->plugin_id = ctx.plugin_id;
    state->executor = ctx.executor;
    state->max_pending = options_.max_pending_per_plugin;
    state->read_pool = read_pool_;
    {
      std::lock_guard<std::mutex> lock(states_mutex_);
      if (states_.find(ctx.plugin_id) != states_.end()) {
        return Status::failure(
            Error::make(ErrorCode::Internal, "该插件已安装 host.storage"));
      }
      states_.emplace(ctx.plugin_id, state);
    }
    sol::state_view lua = ctx.lua;
    ensure_open_metatable(lua);
    sol::table storage_table = lua.create_table();
    storage_table["open"] =
        [this, state](sol::this_state ts,
                      sol::variadic_args args) -> sol::variadic_results {
      return lua_open(ts.lua_state(), state, args);
    };
    host["storage"] = storage_table;
    return Status::success();
  }

  Status commit(const PluginModuleContext &) { return Status::success(); }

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
      if (open_pool_) {
        open_pool_->stop();
      }
      if (read_pool_) {
        read_pool_->stop();
      }
    } catch (...) {
    }
  }

  sol::variadic_results lua_open(lua_State *L,
                                 const std::shared_ptr<PluginState> &state,
                                 const sol::variadic_args &args) {
    sol::state_view view(L);
    auto reject_args = [&view](std::string message) -> sol::variadic_results {
      sol::variadic_results out;
      out.push_back(sol::object(view.lua_state(), sol::lua_nil));
      sol::table table = view.create_table(0, 3);
      table["code"] = "invalid_request";
      table["message"] = std::move(message);
      table["retryable"] = false;
      out.push_back(table);
      return out;
    };
    if (!state) {
      sol::variadic_results out;
      out.push_back(sol::object(view.lua_state(), sol::lua_nil));
      sol::table table = view.create_table(0, 3);
      table["code"] = "internal";
      table["message"] = "缺少插件存储状态";
      table["retryable"] = false;
      out.push_back(table);
      return out;
    }
    if (args.size() != 1) {
      return reject_args("storage.open 需要且只接受一个字符串参数");
    }
    const sol::object arg = args[0];
    if (arg.get_type() != sol::type::string) {
      return reject_args("entity_id 必须是字符串");
    }
    const std::string entity_id = trim(arg.as<std::string>());
    if (!storage::valid_entity_id(entity_id)) {
      return reject_args("entity_id 必须是有效的 UUID");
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

    ByteIoSubmit reader_submit = make_reader_submit(state);
    OpenPtr pending;
    if (!accepted) {
      pending = std::make_shared<PendingOpen>(state->executor, nullptr,
                                              std::move(reader_submit));
      pending->fail(provider_unavailable(
          "存储打开请求已达上限或存储模块已停止"));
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
      pending = std::make_shared<PendingOpen>(
          state->executor, std::move(on_finish), std::move(reader_submit));
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->opens.erase(
            std::remove_if(state->opens.begin(), state->opens.end(),
                           [](const std::weak_ptr<PendingOpen> &weak) {
                             return weak.expired();
                           }),
            state->opens.end());
        state->opens.push_back(pending);
      }
      SubmitOutcome submitted = SubmitOutcome::Stopping;
      try {
        submitted = open_pool_->submit(
            [this, pending, entity_id](RequestCancel &) mutable {
              try {
                execute_open(pending, entity_id);
              } catch (...) {
                pending->fail(ErrorCode::Internal, "存储打开失败", false);
              }
            });
      } catch (...) {
        submitted = SubmitOutcome::Stopping;
      }
      if (submitted != SubmitOutcome::Accepted) {
        pending->fail(provider_unavailable(
            submitted == SubmitOutcome::QueueFull
                ? "存储打开队列已满"
                : "存储模块已停止"));
      }
    }

    if (state->executor) {
      state->executor->track(pending);
      std::weak_ptr<PendingOpen> weak_pending = pending;
      state->executor->bind_coroutine_cleanup([weak_pending]() {
        if (auto locked = weak_pending.lock()) {
          locked->cancel();
        }
      });
    }
    push_open_handle(L, std::move(pending));
    sol::variadic_results out;
    out.push_back(sol::stack::pop<sol::object>(L));
    return out;
  }

  std::shared_ptr<storage::IStorageReader> storage_;
  Options options_;
  std::shared_ptr<ITaskPool> open_pool_;
  std::shared_ptr<ITaskPool> read_pool_;
  std::mutex states_mutex_;
  std::map<std::string, std::shared_ptr<PluginState>> states_;
};

StorageModule::StorageModule(std::shared_ptr<storage::IStorageReader> storage)
    : StorageModule(std::move(storage), Options{}) {}

StorageModule::StorageModule(std::shared_ptr<storage::IStorageReader> storage,
                             Options options)
    : impl_(std::make_unique<Impl>(std::move(storage), options)) {}

StorageModule::~StorageModule() = default;

Status StorageModule::install(const PluginModuleContext &ctx) {
  return impl_->install(ctx);
}
Status StorageModule::commit(const PluginModuleContext &ctx) {
  return impl_->commit(ctx);
}
void StorageModule::discard(const PluginModuleContext &ctx) noexcept {
  impl_->discard(ctx);
}
void StorageModule::close() noexcept { impl_->close(); }

} // namespace musicd::plugin
