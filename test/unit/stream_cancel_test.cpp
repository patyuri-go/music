// 流式取消状态机的纯单元测试：handoff 中止、setup 收尾恰好一次。
//
// 真实连接上的 50ms 断连轮询（arm_stream_watch）依赖 trantor 连接，
// 由集成测试覆盖；本文件只压与连接无关的契约。

#include "streaming/stream_cancel.h"

#include "media_library/request_cancel.h"

#include <drogon/HttpResponse.h>
#include <trantor/net/AsyncStream.h>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>

namespace {

using media_library::RequestCancel;
using media_library::StopReason;
using stream_http::ResponsePtr;
using stream_http::stream_detail::finish_setup;
using stream_http::stream_detail::setup_stop_response;
using stream_http::stream_detail::StreamHandoff;
using stream_http::stream_detail::StreamRequestState;

// 记录 close 的假 AsyncStream：ResponseStream 析构时必定调用 close()。
class FakeAsyncStream : public trantor::AsyncStream {
public:
  explicit FakeAsyncStream(std::shared_ptr<std::atomic<int>> closed)
      : closed_(std::move(closed)) {}

  bool send(const char *, std::size_t) override { return true; }

  void close() override {
    if (closed_) {
      closed_->fetch_add(1);
    }
  }

private:
  std::shared_ptr<std::atomic<int>> closed_;
};

drogon::ResponseStreamPtr make_stream(
    const std::shared_ptr<std::atomic<int>> &closed) {
  return std::make_unique<drogon::ResponseStream>(
      std::make_unique<FakeAsyncStream>(closed));
}

TEST(StreamHandoffTest, AbortWakesTakeAndReturnsNull) {
  auto handoff = std::make_shared<StreamHandoff>();
  std::atomic<bool> took{false};
  std::thread worker([handoff, &took] {
    // take 会一直等到 abort 或超时；abort 必须把它立刻唤醒。
    const auto stream = handoff->take(5000);
    EXPECT_EQ(stream, nullptr);
    took.store(true);
  });

  // 给 worker 一点时间进入等待，再中止。
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  handoff->abort();
  worker.join();
  EXPECT_TRUE(took.load());
  EXPECT_TRUE(handoff->aborted.load());
}

TEST(StreamHandoffTest, AbortIsIdempotent) {
  auto handoff = std::make_shared<StreamHandoff>();
  handoff->abort();
  handoff->abort();
  EXPECT_TRUE(handoff->aborted.load());
  EXPECT_EQ(handoff->take(0), nullptr);
}

TEST(StreamHandoffTest, LateDeliverAfterAbortIsDiscardedAndClosed) {
  auto handoff = std::make_shared<StreamHandoff>();
  auto closed = std::make_shared<std::atomic<int>>(0);
  handoff->abort();

  // 中止之后 IO 线程才把流交进来：不能保存，必须就地析构（close 恰好一次）。
  handoff->deliver(make_stream(closed));
  EXPECT_EQ(closed->load(), 1);
  EXPECT_EQ(handoff->take(0), nullptr);
}

TEST(StreamHandoffTest, DeliverBeforeAbortIsHandedOver) {
  auto handoff = std::make_shared<StreamHandoff>();
  auto closed = std::make_shared<std::atomic<int>>(0);
  handoff->deliver(make_stream(closed));

  auto stream = handoff->take(1000);
  ASSERT_NE(stream, nullptr);
  stream->close();
  EXPECT_EQ(closed->load(), 1);
}

TEST(StreamHandoffTest, AwaitDownstreamSpaceReturnsFalseWhenAborted) {
  auto handoff = std::make_shared<StreamHandoff>();
  handoff->client_blocked.store(true);
  handoff->abort();
  EXPECT_FALSE(stream_http::stream_detail::await_downstream_space(handoff, 1000));
}

TEST(StreamHandoffTest, AwaitDownstreamSpaceSeesProgress) {
  auto handoff = std::make_shared<StreamHandoff>();
  handoff->blocked_at.store(1000);
  handoff->sent_bytes.store(4096);
  handoff->client_blocked.store(true);
  EXPECT_TRUE(stream_http::stream_detail::await_downstream_space(handoff, 1000));
  EXPECT_FALSE(handoff->client_blocked.load());
}

TEST(StreamRequestStateTest, FinishSetupCommitsOnceAndClearsDeadline) {
  auto state = std::make_shared<StreamRequestState>();
  const std::int64_t deadline = media_library::monotonic_ms() + 60 * 1000;
  state->cancel = std::make_shared<RequestCancel>(deadline);
  std::atomic<int> calls{0};
  state->callback = [&calls](const ResponsePtr &) { calls.fetch_add(1); };

  EXPECT_TRUE(finish_setup(state, http_server::textResponse(200, "ok"),
                           /*keep_watch=*/false));
  EXPECT_EQ(calls.load(), 1);
  EXPECT_TRUE(state->settled);
  EXPECT_TRUE(state->committed);
  // 提交后长音频不应再被 setup 预算打断。
  EXPECT_FALSE(state->cancel->deadline().has_value());

  // 第二次调用必须被拒绝，且不再回调。
  EXPECT_FALSE(finish_setup(state, http_server::textResponse(200, "late"),
                            /*keep_watch=*/false));
  EXPECT_EQ(calls.load(), 1);
}

TEST(StreamRequestStateTest, FinishWithoutResponseSendsNothing) {
  auto state = std::make_shared<StreamRequestState>();
  const std::int64_t deadline = media_library::monotonic_ms() + 60 * 1000;
  state->cancel = std::make_shared<RequestCancel>(deadline);
  std::atomic<int> calls{0};
  state->callback = [&calls](const ResponsePtr &) { calls.fetch_add(1); };

  EXPECT_TRUE(finish_setup(state, nullptr, /*keep_watch=*/false));
  EXPECT_EQ(calls.load(), 0);
  EXPECT_TRUE(state->settled);
  EXPECT_FALSE(state->committed);
  // 没交出响应就不算提交，deadline 保持原样。
  ASSERT_TRUE(state->cancel->deadline().has_value());
  EXPECT_EQ(*state->cancel->deadline(), deadline);
}

TEST(StreamRequestStateTest, CommittedStreamKeepsWatch) {
  auto state = std::make_shared<StreamRequestState>();
  state->cancel = std::make_shared<RequestCancel>();
  state->callback = [](const ResponsePtr &) {};

  EXPECT_TRUE(finish_setup(state, http_server::textResponse(200, "ok"),
                           /*keep_watch=*/true));
  // 有泵的远程流要在提交后继续盯断连。
  EXPECT_TRUE(state->keep_watch);
}

TEST(StreamRequestStateTest, SetupStopResponseMapsReason) {
  auto state = std::make_shared<StreamRequestState>();

  state->cancel = std::make_shared<RequestCancel>();
  state->cancel->cancel(StopReason::ClientGone);
  EXPECT_EQ(setup_stop_response(state), nullptr);

  state->cancel = std::make_shared<RequestCancel>(std::int64_t{0});
  ASSERT_TRUE(state->cancel->should_stop());
  ASSERT_EQ(state->cancel->reason(), StopReason::Deadline);
  const ResponsePtr timeout = setup_stop_response(state);
  ASSERT_NE(timeout, nullptr);
  EXPECT_EQ(timeout->statusCode(), drogon::k504GatewayTimeout);
  EXPECT_NE(std::string(timeout->body()).find("Timeout"), std::string::npos);
}

} // namespace
