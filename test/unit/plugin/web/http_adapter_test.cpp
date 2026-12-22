// HTTP 适配层（Drogon ⇄ WebModule）的单元测试。
//
// 不启动 Drogon 服务：直接构造 HttpAdapterState 或走 handle_adapter_request，
// 覆盖四个结束路径——正常写回、超时 504、断连丢弃、取消丢弃——以及
// "适配入口已经返回、响应稍后才交给 responder" 这一回归场景
// （此前 responder 只持有 weak_ptr，状态析构后响应被静默丢弃）。

#include "http_adapter.h"

#include "core/json_util.h"
#include "core/request_cancel.h"
#include "web_internal.h"

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <gtest/gtest.h>

#include <memory>
#include <optional>
#include <string>

namespace {

using musicd::ErrorCode;
using musicd::monotonic_ms;
using musicd::RequestCancel;
using musicd::StopReason;
using musicd::plugin::WebModule;
using musicd::plugin::detail::AdapterDispatch;
using musicd::plugin::detail::HttpAdapterState;
using musicd::plugin::detail::finish_adapter_http;
using musicd::plugin::detail::handle_adapter_request;
using musicd::plugin::detail::poll_adapter_http;

using http_server::ResponsePtr;

drogon::HttpRequestPtr make_request(drogon::HttpMethod method,
                                    const std::string &path,
                                    std::string body = "{}") {
  auto req = drogon::HttpRequest::newHttpRequest();
  req->setMethod(method);
  req->setPath(path);
  req->setBody(std::move(body));
  return req;
}

// 延迟响应：dispatch 只把 responder 存起来就返回，模拟经过 ActionPool 的
// 真实异步路径。修复前状态在 handle_adapter_request 返回时析构，响应丢失。
TEST(HttpAdapterTest, ResponderOutlivesAdapterEntry) {
  const auto req = make_request(drogon::Post, "/plugins/demo-id/api/echo");

  WebModule::Responder deferred;
  AdapterDispatch dispatch = [&deferred](WebModule::HttpRequest request,
                                         std::shared_ptr<RequestCancel>,
                                         WebModule::Responder responder) {
    EXPECT_EQ(request.method, "POST");
    EXPECT_EQ(request.path, "/plugins/demo-id/api/echo");
    EXPECT_EQ(request.body, "{}");
    deferred = std::move(responder);
  };

  std::optional<ResponsePtr> received;
  int calls = 0;
  handle_adapter_request(
      dispatch, 0, req,
      [&](const ResponsePtr &response) {
        ++calls;
        received = response;
      },
      "demo-id/api/echo");

  ASSERT_TRUE(deferred);

  // 适配入口已经返回：状态必须仍然存活。
  deferred(WebModule::HttpResponse{200, "{\"value\":1}", "application/json", {}});

  ASSERT_EQ(calls, 1);
  ASSERT_TRUE(received.has_value());
  ASSERT_TRUE(*received);
  EXPECT_EQ((*received)->statusCode(), drogon::k200OK);
  EXPECT_EQ(std::string((*received)->body()), "{\"value\":1}");
}

// 同步立即响应：回调恰好一次，重复响应不得二次写回。
TEST(HttpAdapterTest, ImmediateResponseFinishesOnce) {
  const auto req = make_request(drogon::Get, "/plugins/demo-id/api/echo");

  WebModule::Responder responder_after;
  AdapterDispatch dispatch = [&responder_after](WebModule::HttpRequest,
                                                std::shared_ptr<RequestCancel>,
                                                WebModule::Responder responder) {
    responder(WebModule::HttpResponse{202, "first", "application/json", {}});
    responder(WebModule::HttpResponse{500, "second", "application/json", {}});
    responder_after = std::move(responder);
  };

  int calls = 0;
  std::string body;
  handle_adapter_request(
      dispatch, 0, req,
      [&](const ResponsePtr &response) {
        ++calls;
        body = response ? std::string(response->body()) : std::string();
      },
      "demo-id/api/echo");

  EXPECT_EQ(calls, 1);
  EXPECT_EQ(body, "first");

  // 状态已经结束，后续响应同样被吞掉。
  responder_after(WebModule::HttpResponse{500, "third", "application/json", {}});
  EXPECT_EQ(calls, 1);
}

// ActionPool 队列满时 dispatch 立即给出 provider_unavailable 信封，
// 适配层必须原样映射为 503 + error.code。
TEST(HttpAdapterTest, QueueFullEnvelopePassesThrough) {
  const auto req = make_request(drogon::Post, "/plugins/demo-id/api/echo");

  AdapterDispatch dispatch = [](WebModule::HttpRequest,
                                std::shared_ptr<RequestCancel>,
                                WebModule::Responder responder) {
    musicd::Error error =
        musicd::Error::make(ErrorCode::ProviderUnavailable, "插件 action 队列已满");
    error.retryable = true;
    error.retry_after = 1;
    responder(musicd::plugin::detail::make_error_response(error));
  };

  std::optional<ResponsePtr> received;
  handle_adapter_request(
      dispatch, 0, req,
      [&](const ResponsePtr &response) { received = response; },
      "demo-id/api/echo");

  ASSERT_TRUE(received.has_value());
  ASSERT_TRUE(*received);
  EXPECT_EQ((*received)->statusCode(), drogon::k503ServiceUnavailable);
  const auto parsed = json_util::parse(std::string((*received)->body()));
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ((*parsed)["error"]["code"].asString(), "provider_unavailable");
  EXPECT_TRUE((*parsed)["error"]["retryable"].asBool());
}

// 超时：poll 一次性写出 504，并把取消原因归为 Deadline。
TEST(HttpAdapterTest, DeadlineBecomesTimeoutResponse) {
  auto state = std::make_shared<HttpAdapterState>();
  auto cancel = std::make_shared<RequestCancel>(monotonic_ms() - 5);
  state->cancel = cancel;
  state->alive = [] { return true; };

  int calls = 0;
  std::optional<ResponsePtr> received;
  state->callback = [&](const ResponsePtr &response) {
    ++calls;
    received = response;
  };

  EXPECT_TRUE(poll_adapter_http(state));
  EXPECT_EQ(cancel->reason(), StopReason::Deadline);
  ASSERT_EQ(calls, 1);
  ASSERT_TRUE(received.has_value());
  ASSERT_TRUE(*received);
  EXPECT_EQ((*received)->statusCode(), drogon::k504GatewayTimeout);

  // 已经结束之后再次轮询不再写回。
  EXPECT_TRUE(poll_adapter_http(state));
  EXPECT_EQ(calls, 1);
}

// 断连：不写回任何响应，取消原因归为 ClientGone；迟到的响应也不写回。
TEST(HttpAdapterTest, ClientGoneDropsResponse) {
  auto state = std::make_shared<HttpAdapterState>();
  auto cancel = std::make_shared<RequestCancel>();
  state->cancel = cancel;
  state->alive = [] { return false; };

  int calls = 0;
  state->callback = [&](const ResponsePtr &) { ++calls; };

  EXPECT_TRUE(poll_adapter_http(state));
  EXPECT_EQ(cancel->reason(), StopReason::ClientGone);
  EXPECT_EQ(calls, 0);

  finish_adapter_http(state, []
                      {
                        auto late = drogon::HttpResponse::newHttpResponse();
                        late->setStatusCode(drogon::k200OK);
                        late->setBody("late");
                        return late;
                      }());
  EXPECT_EQ(calls, 0);
}

// 非超时原因的取消（例如插件关闭）同样只丢弃，不写回。
TEST(HttpAdapterTest, NonDeadlineCancelDropsResponse) {
  auto state = std::make_shared<HttpAdapterState>();
  auto cancel = std::make_shared<RequestCancel>();
  state->cancel = cancel;
  state->alive = [] { return true; };
  cancel->cancel(StopReason::ClientGone);

  int calls = 0;
  state->callback = [&](const ResponsePtr &) { ++calls; };

  EXPECT_TRUE(poll_adapter_http(state));
  EXPECT_EQ(cancel->reason(), StopReason::ClientGone);
  EXPECT_EQ(calls, 0);
}

// 没有 EventLoop（例如单元测试里构造的请求）时必须安全跳过定时器。
TEST(HttpAdapterTest, ArmTimerWithoutLoopIsNoop) {
  auto state = std::make_shared<HttpAdapterState>();
  state->cancel = std::make_shared<RequestCancel>();
  musicd::plugin::detail::arm_adapter_timer(state);
  EXPECT_EQ(state->timer, 0);
}

} // namespace
