// http_api_pool::Pool 的纯单元测试：执行、队列上限与停止语义。

#include "http_api_pool.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <thread>
#include <utility>

namespace {

TEST(HttpApiPoolTest, ExecutesSubmittedTask) {
  http_api_pool::Pool pool(2, 4);
  std::promise<int> done;
  EXPECT_TRUE(pool.submit([&done] { done.set_value(42); }));
  EXPECT_EQ(done.get_future().get(), 42);
  EXPECT_EQ(pool.workers(), 2);
}

TEST(HttpApiPoolTest, RejectsWhenQueueIsFull) {
  http_api_pool::Pool pool(1, 1);

  std::promise<void> started;
  std::promise<void> release;
  std::future<void> started_future = started.get_future();
  std::future<void> release_future = release.get_future();

  ASSERT_TRUE(pool.submit([&started, &release_future] {
    started.set_value();
    release_future.wait();
  }));
  started_future.wait();

  // 一个在跑、一个在队，第三个必须立即被拒绝。
  ASSERT_TRUE(pool.submit([] {}));
  EXPECT_FALSE(pool.submit([] {}));

  release.set_value();
  pool.stop();
}

TEST(HttpApiPoolTest, StopWaitsForRunningTask) {
  http_api_pool::Pool pool(1, 4);
  std::promise<void> started;
  std::promise<void> release;
  std::future<void> started_future = started.get_future();
  std::future<void> release_future = release.get_future();

  ASSERT_TRUE(pool.submit([&started, &release_future] {
    started.set_value();
    release_future.wait();
  }));
  started_future.wait();

  std::future<void> stopped =
      std::async(std::launch::async, [&pool] { pool.stop(); });
  // stop() 会等正在执行的任务；释放后它才能返回。
  release.set_value();
  stopped.get();
  EXPECT_FALSE(pool.submit([] {}));
}

TEST(HttpApiPoolTest, StopDiscardsQueuedTasks) {
  http_api_pool::Pool pool(1, 4);

  std::promise<void> started;
  std::promise<void> release;
  std::future<void> release_future = release.get_future();
  ASSERT_TRUE(pool.submit([&started, &release_future] {
    started.set_value();
    release_future.wait();
  }));
  started.get_future().wait();

  std::atomic<bool> queued_ran{false};
  ASSERT_TRUE(pool.submit([&queued_ran] { queued_ran.store(true); }));

  std::future<void> stopped =
      std::async(std::launch::async, [&pool] { pool.stop(); });
  // 等 stop() 先置 stopping_，否则放行后 worker 可能抢到队列里的任务。
  for (int i = 0; i < 500 && !pool.stopping(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  ASSERT_TRUE(pool.stopping());
  release.set_value();
  stopped.get();
  EXPECT_FALSE(queued_ran.load());
}

} // namespace
