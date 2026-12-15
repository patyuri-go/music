#include "plugin/http/pending_request.h"

#include <sol/sol.hpp>

#include <exception>
#include <utility>

namespace musicd::plugin {
namespace {

sol::table make_error_table(sol::state_view co,
                            const PendingRequest::ErrorInfo &error) {
  sol::table table = co.create_table(0, 3);
  table["code"] = error.code;
  table["message"] = error.message;
  table["retryable"] = error.retryable;
  return table;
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

int PendingRequest::push_results(sol::state_view co) {
  Result result;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    result = result_;
  }
  awaiting_.store(false, std::memory_order_release);

  lua_State *L = co.lua_state();
  if (result.ok) {
    const Response &response = result.response;
    sol::table resp = co.create_table(0, 4);
    resp["status"] = static_cast<lua_Integer>(response.status);
    sol::table headers =
        co.create_table(0, static_cast<int>(response.headers.size()));
    for (const auto &entry : response.headers) {
      headers[entry.first] = entry.second;
    }
    resp["headers"] = headers;
    resp["body"] = response.body;
    resp["final_url"] = response.final_url;
    sol::stack::push(L, resp);
    sol::stack::push(L, sol::lua_nil);
    return 2;
  }

  sol::stack::push(L, sol::lua_nil);
  sol::stack::push(L, make_error_table(co, result.error));
  return 2;
}

} // namespace musicd::plugin
