// net::HttpTransport 注入测试：验证网易云 transport 不再直接绑死
// http_client::Client，测试可以在不起本地 HTTP 服务的情况下替换一次性请求。

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

#include "media/library.h"
#include "net/http_client.h"
#include "providers/netease/api/transport.h"

namespace {

class FakeHttpTransport final : public http_client::HttpTransport {
public:
  http_client::Response request(
      const std::string &method, const std::string &path,
      const std::vector<std::string> &headers, const std::string &body,
      const http_client::CancelHook &cancelled,
      std::int64_t timeout_ms) override {
    (void)headers;
    (void)body;
    (void)cancelled;
    (void)timeout_ms;
    ++calls;
    last_method = method;
    last_path = path;
    return response;
  }

  int calls = 0;
  std::string last_method;
  std::string last_path;
  http_client::Response response;
};

} // namespace

TEST(HttpTransportInjection, FactoryUsesInjectedTransport) {
  auto fake = std::make_shared<FakeHttpTransport>();
  fake->response.status = 200;
  fake->response.body = R"({"code":200})";

  api_enhanced::NeteaseTransportOptions options;
  options.api_base = "http://127.0.0.1:3000/netease/";

  auto transport = api_enhanced::make_http_transport(options, fake);
  ASSERT_NE(transport, nullptr);

  const media_library::Result<api_enhanced::NeteaseResponse> result =
      transport->get("/login/status", {}, media_library::CallContext{});

  ASSERT_TRUE(result.ok()) << result.error().message;
  EXPECT_EQ(result.value().body, R"({"code":200})");
  EXPECT_EQ(fake->calls, 1);
  EXPECT_EQ(fake->last_method, "GET");
  // 路径前缀来自 api_base，query 由 transport 负责拼。
  EXPECT_EQ(fake->last_path.rfind("/netease/login/status?", 0), 0u)
      << fake->last_path;
}

TEST(HttpTransportInjection, InjectedTransportAllowsEmptyApiBase) {
  auto fake = std::make_shared<FakeHttpTransport>();
  fake->response.status = 200;
  fake->response.body = R"({"code":200})";

  api_enhanced::NeteaseTransportOptions options;
  auto transport = api_enhanced::make_http_transport(options, fake);
  ASSERT_NE(transport, nullptr);

  const media_library::Result<api_enhanced::NeteaseResponse> result =
      transport->get("/login/status", {}, media_library::CallContext{});
  ASSERT_TRUE(result.ok()) << result.error().message;
  EXPECT_EQ(result.value().body, R"({"code":200})");
  EXPECT_EQ(fake->last_path.rfind("/login/status?", 0), 0u)
      << fake->last_path;
}

TEST(HttpTransportInjection, NoInjectedTransportRejectsInvalidApiBase) {
  api_enhanced::NeteaseTransportOptions options;
  options.api_base = "not-a-url";
  EXPECT_EQ(api_enhanced::make_http_transport(options), nullptr);
}
