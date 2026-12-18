#ifndef PLUGIN_HTTP_PENDING_REQUEST_H
#define PLUGIN_HTTP_PENDING_REQUEST_H

#include "net/cookie_jar.h"
#include "plugin/plugin_host.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace musicd::plugin {

// 一次 host.http 请求的异步状态。工作线程只写 C++ 状态并调用 executor->post()
// 唤醒 runner；push_results() 只在 runner 线程的 Lua C 函数内被调用。
class PendingRequest final : public PluginAwaitable {
public:
  struct Request {
    std::string method = "GET";
    std::string url;
    // 已格式化为 "Name: value" 的请求头，交给 http_client::HttpTransport。
    std::vector<std::string> headers;
    std::string body;
    std::int64_t timeout_ms = 10000;
    // 省略时由 HttpModule 填入该插件的默认 jar。
    std::shared_ptr<http_client::CookieJar> cookie_jar;
  };

  struct Response {
    long status = 0;
    std::map<std::string, std::string> headers;
    std::string body;
    std::string final_url;
  };

  struct ErrorInfo {
    std::string code;
    std::string message;
    bool retryable = false;
  };

  PendingRequest(std::shared_ptr<PluginExecutor> executor,
                 std::function<void()> on_finish);
  ~PendingRequest() override = default;

  bool ready() const noexcept override;
  int push_results(sol::state_view co) override;
  void cancel() noexcept override;

  bool is_cancelled() const noexcept;
  // 一个请求只允许一个等待者：等待中再次 await 返回 false。
  bool mark_awaiting() noexcept;
  void clear_awaiting() noexcept;

  const std::shared_ptr<PluginExecutor> &executor() const noexcept {
    return executor_;
  }

  void complete(Response response) noexcept;
  void fail(ErrorInfo error) noexcept;

private:
  struct Result {
    bool ok = false;
    Response response;
    ErrorInfo error;
  };

  bool finish(Result result) noexcept;
  void wake() noexcept;

  std::shared_ptr<PluginExecutor> executor_;
  std::function<void()> on_finish_;
  mutable std::mutex mutex_;
  std::atomic<bool> ready_{false};
  std::atomic<bool> cancelled_{false};
  std::atomic<bool> awaiting_{false};
  bool finished_ = false; // guarded by mutex_
  Result result_;         // guarded by mutex_
};

} // namespace musicd::plugin

#endif // PLUGIN_HTTP_PENDING_REQUEST_H
