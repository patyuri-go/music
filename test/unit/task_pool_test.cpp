// musicd::ITaskPool 的纯单元测试：执行、队列上限与停止语义。

#include "core/task_pool.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <thread>
#include <utility>

namespace {

std::shared_ptr<musicd::ITaskPool> make_pool(std::size_t workers,
                                             std::size_t queue) {
  musicd::TaskPoolOptions options;
  options.workers = workers;
  options.queue_capacity = queue;
  return musicd::make_task_pool(options);
}

TEST(TaskPoolTest, ExecutesSubmittedTask) {
  auto pool = make_pool(2, 4);
  std::promise<int> done;
  std::future<int> value = done.get_future();
  EXPECT_EQ(pool->submit([&done](musicd::RequestCancel &) {
    done.set_value(42);
  }),
            musicd::SubmitOutcome::Accepted);
  EXPECT_EQ(value.get(), 42);
  EXPECT_EQ(pool->workers(), 2u);
}

TEST(TaskPoolTest, RejectsWhenQueueIsFull) {
  auto pool = make_pool(1, 1);

  std::promise<void> started;
  std::promise<void> release;
  std::future<void> started_future = started.get_future();
  std::future<void> release_future = release.get_future();

  ASSERT_EQ(pool->submit([&started, &release_future](
                             musicd::RequestCancel &) {
    started.set_value();
    release_future.wait();
  }),
            musicd::SubmitOutcome::Accepted);
  started_future.wait();

  // 一个在跑、一个在队，第三个必须立即被拒绝。
  ASSERT_EQ(pool->submit([](musicd::RequestCancel &) {}),
            musicd::SubmitOutcome::Accepted);
  EXPECT_EQ(pool->submit([](musicd::RequestCancel &) {}),
            musicd::SubmitOutcome::QueueFull);

  release.set_value();
  pool->stop();
}

TEST(TaskPoolTest, StopWaitsForRunningTask) {
  auto pool = make_pool(1, 4);
  std::promise<void> started;
  std::promise<void> release;
  std::future<void> started_future = started.get_future();
  std::future<void> release_future = release.get_future();

  ASSERT_EQ(pool->submit([&started, &release_future](
                             musicd::RequestCancel &) {
    started.set_value();
    release_future.wait();
  }),
            musicd::SubmitOutcome::Accepted);
  started_future.wait();

  std::future<void> stopped =
      std::async(std::launch::async, [&pool] { pool->stop(); });
  // stop() 会等正在执行的任务；释放后它才能返回。
  release.set_value();
  stopped.get();
  EXPECT_EQ(pool->submit([](musicd::RequestCancel &) {}),
            musicd::SubmitOutcome::Stopping);
}

TEST(TaskPoolTest, StopDiscardsQueuedTasks) {
  auto pool = make_pool(1, 4);

  std::promise<void> started;
  std::promise<void> release;
  std::future<void> release_future = release.get_future();
  ASSERT_EQ(pool->submit([&started, &release_future](
                             musicd::RequestCancel &) {
    started.set_value();
    release_future.wait();
  }),
            musicd::SubmitOutcome::Accepted);
  started.get_future().wait();

  std::atomic<bool> queued_ran{false};
  ASSERT_EQ(pool->submit([&queued_ran](musicd::RequestCancel &) {
    queued_ran.store(true);
  }),
            musicd::SubmitOutcome::Accepted);

  std::future<void> stopped =
      std::async(std::launch::async, [&pool] { pool->stop(); });
  // 唯一的 worker 还占在执行中的任务上，排队任务不可能被取走；
  // 等 stop() 把队列清掉后再放行。
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  release.set_value();
  stopped.get();
  EXPECT_FALSE(queued_ran.load());
}

} // namespace
