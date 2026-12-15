#include "plugin/http/pending_request.h"

#include <lua.hpp>

#include <exception>
#include <utility>

namespace musicd::plugin {
namespace {

void push_error_table(lua_State *L, const PendingRequest::ErrorInfo &error) {
  lua_createtable(L, 0, 3);
  lua_pushlstring(L, error.code.data(), error.code.size());
  lua_setfield(L, -2, "code");
  lua_pushlstring(L, error.message.data(), error.message.size());
  lua_setfield(L, -2, "message");
  lua_pushboolean(L, error.retryable ? 1 : 0);
  lua_setfield(L, -2, "retryable");
}

} // namespace

PendingRequest::PendingRequest(std::shared_ptr<PluginExecutor> executor,
                               std::function<void()> on_finish)
    : executor_(std::move(executor)), on_finish_(std::move(on_finish)) {}

bool PendingRequest::ready() const noexcept {
  return ready_.load(std::memory_order_acquire);
}

void PendingRequest::wake() noexcept {
  if (!executor_) {
    return;
  }
  try {
    executor_->post([] {});
  } catch (...) {
    // 关闭阶段唤醒失败不影响请求状态本身。
  }
}

bool PendingRequest::finish(Result result) noexcept {
  bool first = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!finished_) {
      finished_ = true;
      result_ = std::move(result);
      ready_.store(true, std::memory_order_release);
      first = true;
    }
  }
  if (!first) {
    return false;
  }
  if (on_finish_) {
    try {
      on_finish_();
    } catch (...) {
    }
  }
  wake();
  return true;
}

void PendingRequest::complete(Response response) noexcept {
  Result result;
  result.ok = true;
  result.response = std::move(response);
  finish(std::move(result));
}

void PendingRequest::fail(ErrorInfo error) noexcept {
  Result result;
  result.ok = false;
  result.error = std::move(error);
  finish(std::move(result));
}

void PendingRequest::cancel() noexcept {
  cancelled_.store(true, std::memory_order_release);
  if (ready_.load(std::memory_order_acquire)) {
    return;
  }
  Result result;
  result.ok = false;
  result.error = ErrorInfo{"cancelled", "请求已取消", false};
  finish(std::move(result));
}

bool PendingRequest::is_cancelled() const noexcept {
  return cancelled_.load(std::memory_order_acquire);
}

bool PendingRequest::mark_awaiting() noexcept {
  bool expected = false;
  return awaiting_.compare_exchange_strong(expected, true,
                                           std::memory_order_acq_rel);
}

void PendingRequest::clear_awaiting() noexcept {
  awaiting_.store(false, std::memory_order_release);
}

int PendingRequest::push_results(lua_State *co) {
  Result result;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    result = result_;
  }
  awaiting_.store(false, std::memory_order_release);

  if (result.ok) {
    const Response &response = result.response;
    lua_createtable(co, 0, 4);
    lua_pushinteger(co, static_cast<lua_Integer>(response.status));
    lua_setfield(co, -2, "status");
    lua_createtable(co, 0, static_cast<int>(response.headers.size()));
    for (const auto &entry : response.headers) {
      lua_pushlstring(co, entry.first.data(), entry.first.size());
      lua_pushlstring(co, entry.second.data(), entry.second.size());
      lua_settable(co, -3);
    }
    lua_setfield(co, -2, "headers");
    lua_pushlstring(co, response.body.data(), response.body.size());
    lua_setfield(co, -2, "body");
    lua_pushlstring(co, response.final_url.data(), response.final_url.size());
    lua_setfield(co, -2, "final_url");
    lua_pushnil(co);
    return 2;
  }

  lua_pushnil(co);
  push_error_table(co, result.error);
  return 2;
}

} // namespace musicd::plugin
