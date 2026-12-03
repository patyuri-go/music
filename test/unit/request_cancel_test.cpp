// 请求取消令牌的纯单元测试：只覆盖单向、首个原因获胜与惰性 deadline。

#include "media_library/request_cancel.h"

#include <gtest/gtest.h>

#include <cstdint>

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

} // namespace
