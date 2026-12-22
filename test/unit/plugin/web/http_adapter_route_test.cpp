// 插件 HTTP action 的真实路由冒烟测试。
//
// 前一组单测直接调用 handle_adapter_request，绕过了 Drogon；这一组走完整
// 链路：真实监听端口 → pre-routing 端口前缀 → /plugins/(.*) 异步路由 →
// 适配层 → WebModule action 池 → Lua handler → 响应写回客户端。
// gtest_discover_tests 每个用例独立进程运行，drogon::app() 单例不会污染其他用例。

#include "http/server.h"
#include "web/web_test_support.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <curl/curl.h>
#include <drogon/drogon.h>
#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <string>
#include <thread>

namespace {

namespace web_test = musicd::plugin::web_test;

struct CurlGlobal {
  CurlGlobal() { curl_global_init(CURL_GLOBAL_DEFAULT); }
  ~CurlGlobal() { curl_global_cleanup(); }
};

// 让内核挑一个空闲端口：Drogon 的 addListener 不接受 0。
int free_port() {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return 0;
  }
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  int port = 0;
  if (::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0) {
    socklen_t len = sizeof(addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr *>(&addr), &len) == 0) {
      port = ::ntohs(addr.sin_port);
    }
  }
  ::close(fd);
  return port;
}

size_t write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
  auto *out = static_cast<std::string *>(userdata);
  out->append(ptr, size * nmemb);
  return size * nmemb;
}

struct PostResult {
  CURLcode code = CURLE_FAILED_INIT;
  long status = 0;
  std::string body;
};

PostResult post_json(const std::string &url, const std::string &json) {
  PostResult result;
  CURL *handle = curl_easy_init();
  if (!handle) {
    return result;
  }
  curl_slist *headers =
      curl_slist_append(nullptr, "Content-Type: application/json");
  curl_easy_setopt(handle, CURLOPT_URL, url.c_str());
  curl_easy_setopt(handle, CURLOPT_POST, 1L);
  curl_easy_setopt(handle, CURLOPT_POSTFIELDS, json.c_str());
  curl_easy_setopt(handle, CURLOPT_POSTFIELDSIZE,
                   static_cast<long>(json.size()));
  curl_easy_setopt(handle, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, write_cb);
  curl_easy_setopt(handle, CURLOPT_WRITEDATA, &result.body);
  curl_easy_setopt(handle, CURLOPT_TIMEOUT, 20L);
  curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L);
  result.code = curl_easy_perform(handle);
  curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &result.status);
  curl_slist_free_all(headers);
  curl_easy_cleanup(handle);
  return result;
}

// 真实 HTTP 请求必须拿到 action 的 JSON 结果；修复前客户端会一直挂到超时。
TEST(PluginWebAdapterRouteTest, ActionResponseReachesClient) {
  CurlGlobal curl;
  web_test::TempTree tree;
  tree.write("demo/web/index.html", "<html></html>");
  web_test::LoadedFixture fixture = web_test::load_plugin(tree, web_test::kEchoPlugin);
  auto loaded = fixture.host->load_all();
  ASSERT_TRUE(loaded.ok()) << loaded.error().message;
  ASSERT_TRUE(loaded.value().errors.empty());

  const int port = free_port();
  ASSERT_GT(port, 0);

  http_server::installPortRouting();
  fixture.web->mount_http(port);

  auto &app = drogon::app();
  app.addListener("127.0.0.1", static_cast<uint16_t>(port));
  app.setThreadNum(2);
  app.setLogLevel(trantor::Logger::kWarn);

  auto ready = std::make_shared<std::promise<void>>();
  app.registerBeginningAdvice([ready]() { ready->set_value(); });
  std::thread server([&app]() { app.run(); });
  const bool started = ready->get_future().wait_for(std::chrono::seconds(10)) ==
                       std::future_status::ready;

  PostResult result;
  if (started) {
    result = post_json("http://127.0.0.1:" + std::to_string(port) +
                           "/plugins/demo-id/api/echo",
                       R"({"a": 1})");
  }

  app.quit();
  server.join();
  fixture.host->close();

  ASSERT_TRUE(started) << "Drogon 未在 10s 内开始监听";
  ASSERT_EQ(result.code, CURLE_OK) << curl_easy_strerror(result.code);
  ASSERT_EQ(result.status, 200) << result.body;

  const auto parsed = json_util::parse(result.body);
  ASSERT_TRUE(parsed.has_value()) << result.body;
  const Json::Value &value = (*parsed)["value"];
  EXPECT_EQ(value["echo"]["a"].asInt(), 1);
  EXPECT_FALSE(value["cancelled"].asBool());
  EXPECT_TRUE(value["deadline"].isNumeric());
}

} // namespace
