// HTTP 阻塞池的边界行为：池满 503、排队过期 504。
//
// 这里不启动 Drogon：run_blocking 的断连检测依赖真实连接，由集成测试覆盖；
// 本文件只压「不执行 handler」与最小 JSON 响应这两条契约。

#include "http_server.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <string>
#include <thread>

namespace {

using http_server::ResponsePtr;

class HttpBlockingTest : public ::testing::Test {
protected:
  void TearDown() override { http_server::stopRequestPool(); }
};

TEST_F(HttpBlockingTest, PoolFullReturns503WithRetryAfter) {
  http_server::startRequestPool(1, 1, 0);

  std::promise<void> started;
  std::promise<void> release;
  std::future<void> release_future = release.get_future();
  std::promise<void> first_done;
  std::promise<void> second_done;

  http_server::detail::run_blocking(
      nullptr,
      [&first_done](const ResponsePtr &) { first_done.set_value(); },
      [&started, &release_future]() {
        started.set_value();
        release_future.wait();
        return http_server::textResponse(200, "ok");
      });
  started.get_future().wait();

  // 第二个任务占满队列；第三个提交必须立即被拒绝。
  http_server::detail::run_blocking(
      nullptr,
      [&second_done](const ResponsePtr &) { second_done.set_value(); },
      [] { return http_server::textResponse(200, "queued"); });

  std::promise<ResponsePtr> busy;
  http_server::detail::run_blocking(
      nullptr,
      [&busy](const ResponsePtr &response) { busy.set_value(response); },
      [] { return http_server::textResponse(200, "must not run"); });

  std::future<ResponsePtr> busy_future = busy.get_future();
  ASSERT_EQ(busy_future.wait_for(std::chrono::seconds(2)),
            std::future_status::ready);
  const ResponsePtr response = busy_future.get();
  ASSERT_NE(response, nullptr);
  EXPECT_EQ(response->statusCode(), drogon::k503ServiceUnavailable);
  EXPECT_EQ(std::string(response->getHeader("retry-after")), "1");
  EXPECT_NE(std::string(response->body()).find("provider_unavailable"),
            std::string::npos);

  release.set_value();
  first_done.get_future().wait();
  second_done.get_future().wait();
}

TEST_F(HttpBlockingTest, QueuedTaskPastDeadlineReturns504WithoutRunning) {
  http_server::startRequestPool(1, 1, 50);

  std::promise<void> started;
  std::promise<void> release;
  std::future<void> release_future = release.get_future();
  std::promise<void> first_done;
  std::promise<ResponsePtr> second_response;
  std::atomic<bool> second_ran{false};

  http_server::detail::run_blocking(
      nullptr,
      [&first_done](const ResponsePtr &) { first_done.set_value(); },
      [&started, &release_future]() {
        started.set_value();
        release_future.wait();
        return http_server::textResponse(200, "ok");
      });
  started.get_future().wait();

  http_server::detail::run_blocking(
      nullptr,
      [&second_response](const ResponsePtr &response) {
        second_response.set_value(response);
      },
      [&second_ran] {
        second_ran.store(true);
        return http_server::textResponse(200, "must not run");
      });

  // 等过整请求预算后再放行第一个任务；worker 取到第二个时已经过期。
  std::this_thread::sleep_for(std::chrono::milliseconds(120));
  release.set_value();

  std::future<ResponsePtr> second_future = second_response.get_future();
  ASSERT_EQ(second_future.wait_for(std::chrono::seconds(2)),
            std::future_status::ready);
  first_done.get_future().wait();
  EXPECT_FALSE(second_ran.load());

  const ResponsePtr response = second_future.get();
  ASSERT_NE(response, nullptr);
  EXPECT_EQ(response->statusCode(), drogon::k504GatewayTimeout);
  EXPECT_NE(std::string(response->body()).find("timeout"), std::string::npos);
}

} // namespace
