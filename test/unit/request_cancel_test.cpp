// 请求取消令牌的纯单元测试：只覆盖单向、首个原因获胜与惰性 deadline。

#include "core/request_cancel.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

namespace {

using media_library::RequestCancel;
using media_library::StopReason;

TEST(RequestCancelTest, FirstReasonWinsAndIsIdempotent) {
  RequestCancel cancel;
  EXPECT_FALSE(cancel.stopped());
  EXPECT_EQ(cancel.reason(), StopReason::None);

  EXPECT_TRUE(cancel.cancel(StopReason::ClientGone));
  EXPECT_TRUE(cancel.stopped());
  EXPECT_EQ(cancel.reason(), StopReason::ClientGone);

  // 后到的原因不能覆盖先到的；重复调用也不改变状态。
  EXPECT_FALSE(cancel.cancel(StopReason::Deadline));
  EXPECT_FALSE(cancel.cancel(StopReason::ClientGone));
  EXPECT_EQ(cancel.reason(), StopReason::ClientGone);
}

TEST(RequestCancelTest, CancelNoneIsIgnored) {
  RequestCancel cancel;
  EXPECT_FALSE(cancel.cancel(StopReason::None));
  EXPECT_FALSE(cancel.stopped());
}

TEST(RequestCancelTest, ExpiredDeadlineLazilyBecomesDeadline) {
  RequestCancel cancel(std::int64_t{0});
  EXPECT_TRUE(cancel.expired());
  EXPECT_TRUE(cancel.should_stop());
  EXPECT_EQ(cancel.reason(), StopReason::Deadline);
  EXPECT_TRUE(cancel.should_stop());
  EXPECT_EQ(cancel.reason(), StopReason::Deadline);
}

TEST(RequestCancelTest, FutureDeadlineDoesNotStop) {
  const std::int64_t deadline = media_library::monotonic_ms() + 60 * 1000;
  RequestCancel cancel(deadline);
  ASSERT_TRUE(cancel.deadline().has_value());
  EXPECT_EQ(*cancel.deadline(), deadline);
  EXPECT_FALSE(cancel.expired());
  EXPECT_FALSE(cancel.should_stop());
  EXPECT_EQ(cancel.reason(), StopReason::None);
}

TEST(RequestCancelTest, NoDeadlineNeverExpires) {
  RequestCancel cancel;
  EXPECT_FALSE(cancel.deadline().has_value());
  EXPECT_FALSE(cancel.expired());
  EXPECT_FALSE(cancel.should_stop());
}

TEST(RequestCancelTest, ClearDeadlineKeepsLongStreamAlive) {
  // 模拟流式入口：setup 有一个已经到期的预算，交出响应后清除。
  RequestCancel cancel(std::int64_t{0});
  ASSERT_TRUE(cancel.expired());

  cancel.clear_deadline();
  EXPECT_FALSE(cancel.deadline().has_value());
  EXPECT_FALSE(cancel.expired());
  // 关键：清除之后再检查也不会把惰性过期记成 Deadline。
  EXPECT_FALSE(cancel.should_stop());
  EXPECT_EQ(cancel.reason(), StopReason::None);
}

TEST(RequestCancelTest, ClearDeadlineDoesNotReviveAnExplicitCancel) {
  // 已经因断连停止的令牌，清除 deadline 也不能让它「复活」。
  RequestCancel cancel(std::int64_t{0});
  ASSERT_TRUE(cancel.cancel(StopReason::ClientGone));

  cancel.clear_deadline();
  EXPECT_FALSE(cancel.deadline().has_value());
  EXPECT_TRUE(cancel.stopped());
  EXPECT_TRUE(cancel.should_stop());
  EXPECT_EQ(cancel.reason(), StopReason::ClientGone);
}

TEST(RequestCancelTest, ClearDeadlineDoesNotReschedule) {
  // 单向：清除后再设过 deadline 也只能还是「无截止时间」。
  const std::int64_t deadline = media_library::monotonic_ms() + 60 * 1000;
  RequestCancel cancel(deadline);
  cancel.clear_deadline();
  EXPECT_FALSE(cancel.deadline().has_value());
  EXPECT_FALSE(cancel.expired());
}

TEST(RequestCancelTest, OnCancelInvokesOnce) {
  RequestCancel cancel;
  int calls = 0;
  auto subscription = cancel.on_cancel([&]() { ++calls; });
  EXPECT_TRUE(static_cast<bool>(subscription));

  EXPECT_TRUE(cancel.cancel(StopReason::ClientGone));
  EXPECT_EQ(calls, 1);
  EXPECT_FALSE(cancel.cancel(StopReason::Deadline));
  EXPECT_EQ(calls, 1);
}

TEST(RequestCancelTest, OnCancelInvokesImmediatelyWhenAlreadyStopped) {
  RequestCancel cancel;
  ASSERT_TRUE(cancel.cancel(StopReason::ClientGone));

  int calls = 0;
  auto subscription = cancel.on_cancel([&]() { ++calls; });
  EXPECT_EQ(calls, 1);
  EXPECT_FALSE(static_cast<bool>(subscription));

  auto throwing = cancel.on_cancel([]() { throw 1; });
  EXPECT_FALSE(static_cast<bool>(throwing));
}

TEST(RequestCancelTest, ResetUnregistersCallback) {
  RequestCancel cancel;
  int calls = 0;
  auto subscription = cancel.on_cancel([&]() { ++calls; });
  EXPECT_TRUE(static_cast<bool>(subscription));

  subscription.reset();
  EXPECT_FALSE(static_cast<bool>(subscription));
  EXPECT_TRUE(cancel.cancel(StopReason::ClientGone));
  EXPECT_EQ(calls, 0);
}

TEST(RequestCancelTest, CallbackExceptionDoesNotSkipOtherCallbacks) {
  RequestCancel cancel;
  int first = 0;
  int second = 0;
  auto first_subscription =
      cancel.on_cancel([&]() {
        ++first;
        throw 1;
      });
  auto second_subscription = cancel.on_cancel([&]() { ++second; });

  bool cancelled = false;
  EXPECT_NO_THROW(cancelled = cancel.cancel(StopReason::ClientGone));
  EXPECT_TRUE(cancelled);
  EXPECT_EQ(first, 1);
  EXPECT_EQ(second, 1);
  EXPECT_FALSE(cancel.cancel(StopReason::Deadline));
  EXPECT_EQ(first, 1);
  EXPECT_EQ(second, 1);
}

TEST(RequestCancelTest, DeadlineExpiryNotifiesSubscribers) {
  RequestCancel cancel(std::int64_t{0});
  bool called = false;
  auto subscription = cancel.on_cancel([&]() { called = true; });

  EXPECT_TRUE(cancel.should_stop());
  EXPECT_TRUE(called);
  EXPECT_EQ(cancel.reason(), StopReason::Deadline);
}

TEST(RequestCancelTest, SelfResetInsideCallbackDoesNotDeadlock) {
  RequestCancel cancel;
  RequestCancel::Subscription subscription;
  bool called = false;
  subscription = cancel.on_cancel([&]() {
    called = true;
    subscription.reset();
  });

  EXPECT_TRUE(cancel.cancel(StopReason::ClientGone));
  EXPECT_TRUE(called);
  EXPECT_FALSE(static_cast<bool>(subscription));
}

TEST(RequestCancelTest, CallbackCanSuppressAnotherPendingSubscription) {
  RequestCancel cancel;
  RequestCancel::Subscription second;
  bool first_called = false;
  bool second_called = false;
  auto first = cancel.on_cancel([&]() {
    first_called = true;
    second.reset();
  });
  second = cancel.on_cancel([&]() { second_called = true; });
  EXPECT_TRUE(static_cast<bool>(first));

  EXPECT_TRUE(cancel.cancel(StopReason::ClientGone));
  EXPECT_TRUE(first_called);
  EXPECT_FALSE(second_called);
  EXPECT_FALSE(static_cast<bool>(second));
}

TEST(RequestCancelTest, ResetWaitsForInFlightCallback) {
  RequestCancel cancel;
  std::mutex mutex;
  std::condition_variable cv;
  bool started = false;
  bool release = false;
  bool finished = false;

  RequestCancel::Subscription subscription =
      cancel.on_cancel([&]() {
        {
          std::lock_guard<std::mutex> lock(mutex);
          started = true;
        }
        cv.notify_all();
        std::unique_lock<std::mutex> lock(mutex);
        cv.wait(lock, [&]() { return release; });
        finished = true;
      });

  std::thread cancel_thread(
      [&]() { cancel.cancel(StopReason::ClientGone); });
  bool wait_started = false;
  {
    std::unique_lock<std::mutex> lock(mutex);
    wait_started = cv.wait_for(lock, std::chrono::seconds(5),
                               [&]() { return started; });
  }
  if (!wait_started) {
    {
      std::lock_guard<std::mutex> lock(mutex);
      release = true;
    }
    cv.notify_all();
    cancel_thread.join();
    FAIL() << "cancel callback did not start";
  }

  std::atomic<bool> reset_started{false};
  std::atomic<bool> reset_done{false};
  std::thread reset_thread([&]() {
    reset_started.store(true);
    subscription.reset();
    reset_done.store(true);
  });
  while (!reset_started.load()) {
    std::this_thread::yield();
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_FALSE(reset_done.load());

  {
    std::lock_guard<std::mutex> lock(mutex);
    release = true;
  }
  cv.notify_all();
  reset_thread.join();
  cancel_thread.join();

  EXPECT_TRUE(reset_done.load());
  EXPECT_TRUE(finished);
}

} // namespace
