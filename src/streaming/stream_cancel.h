#ifndef STREAM_CANCEL_H
#define STREAM_CANCEL_H

// 流式请求的取消状态机：handoff、跨线程状态、setup 收尾、断连/超时裁决。
//
// 这里放的是「与 trantor 连接无关」的部分，方便单测直接覆盖；真正把
// 50ms 轮询挂到连接 IO loop 上的 arm_stream_watch 留在 stream_http.cpp。
//
// 所有权约束：监视器（IO 线程）只置令牌、abort handoff、cancel 上游；
// ResponseStream 只能由泵 worker 调用 send/close。

#include "media_library/request_cancel.h"
#include "streaming/stream_http.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

namespace stream_http {
namespace stream_detail {

using media_library::ByteStream;

// 一个「已准备好、但还没交给 Drogon」的响应，以及交给之后要做的推送。
struct Prepared {
  ResponsePtr response;
  // 非空表示：callback(response) 之后，worker 还要继续泵字节。
  std::function<void()> pump;
};

struct StreamHandoff {
  std::mutex mutex;
  std::condition_variable cv;
  drogon::ResponseStreamPtr stream; // 由 IO 线程写入，worker 取走
  bool ready = false;
  // 下游背压：连接发送缓冲超过高水位时置真，worker 暂停读取。
  //
  // trantor 没有「发送缓冲已排空」的回报（writeCompleteCallback 在 1.5.29
  // 里根本没有被调用），所以高水位回调只能把标志置真、置不了假。worker
  // 用 bytesSent() 的增长作为「socket 还在写」的代理：只要它涨了就说明
  // 客户端在收，解除阻塞；一直不涨、超过 send_timeout_ms 就放弃这条连接。
  std::atomic<bool> client_blocked{false};
  // 由连接 IO 线程写入的 bytesSent() 采样（跨线程读 trantor 成员是数据竞争，
  // 所以只在 IO 线程上读、写进这个 atomic）。
  std::atomic<std::size_t> sent_bytes{0};
  // 触发高水位那一刻的 bytesSent()。worker 只有看到发送字节数超过这个
  // 快照才算「客户端确实在收」，否则一直等或超时放弃。
  std::atomic<std::size_t> blocked_at{0};
  std::condition_variable space_cv;
  // 采样定时器与连接：都只在 IO 线程上写；worker 只读 timer 用于注销。
  std::weak_ptr<trantor::TcpConnection> conn;
  std::atomic<trantor::TimerId> sampler{0};
  // 客户端断开/setup 被抢断时置真：唤醒所有等待者，并让迟到的 deliver 丢弃流。
  std::atomic<bool> aborted{false};

  void deliver(drogon::ResponseStreamPtr value) {
    drogon::ResponseStreamPtr dropped;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (aborted.load()) {
        // 已放弃：不保存，交给锁外析构（close 在 IO 线程上是安全的）。
        dropped = std::move(value);
      } else {
        stream = std::move(value);
        ready = true;
      }
    }
    cv.notify_all();
  }

  // 放弃本次移交：幂等。只置标志并唤醒等待者，绝不碰 ResponseStream ——
  // send/close 只能由泵 worker 调用。加锁与 deliver 的检查串行，避免
  // 「先判 false 再保存」把流留在没人取的 handoff 里。
  void abort() {
    {
      std::lock_guard<std::mutex> lock(mutex);
      aborted.store(true);
    }
    cv.notify_all();
    space_cv.notify_all();
  }

  // 等 ResponseStream 到位。超时或已放弃返回空。
  drogon::ResponseStreamPtr take(int timeout_ms) {
    std::unique_lock<std::mutex> lock(mutex);
    if (!cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                     [this] { return ready || aborted.load(); })) {
      return nullptr;
    }
    if (!ready) {
      return nullptr;
    }
    return std::move(stream);
  }
};

// 等下游腾出空间。返回 false 表示超时（调用方应 cancel + close）。
//
// 判据：触发高水位之后 bytesSent() 又涨了 —— 说明 socket 确实在往客户端
// 写，缓冲在变短。只看「超过水位」那一刻的快照，不会因为水位标志一直为真
// 而永久卡住。
inline bool await_downstream_space(const std::shared_ptr<StreamHandoff> &handoff,
                            int timeout_ms) {
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(timeout_ms);
  std::unique_lock<std::mutex> lock(handoff->mutex);
  while (handoff->client_blocked.load()) {
    if (handoff->aborted.load()) {
      return false;
    }
    const std::size_t sent = handoff->sent_bytes.load();
    if (sent > handoff->blocked_at.load()) {
      handoff->client_blocked.store(false);
      return true;
    }
    if (handoff->space_cv.wait_until(lock, deadline) ==
        std::cv_status::timeout) {
      return false;
    }
  }
  return !handoff->aborted.load();
}

using CancelPtr = std::shared_ptr<media_library::RequestCancel>;

// setup（排队 + resolve + 打开上游 + prepare）与之后推流共用的取消状态。
// 监视器跑在连接 IO 线程，worker 跑在池线程；所有跨线程字段要么是
// atomic，要么在 mutex 下访问。
//
// 所有权约束：监视器只置令牌、abort handoff、cancel 上游；
// ResponseStream 仍然只能由泵 worker 操作。
struct StreamRequestState {
  CancelPtr cancel;
  AsyncCallback callback;
  std::weak_ptr<trantor::TcpConnection> conn;
  trantor::EventLoop *loop = nullptr;
  trantor::TimerId timer = 0;
  std::mutex mutex;
  // setup 是否已收尾（响应已提交，或已由监视器给出结论）。
  bool settled = false;
  // 响应是否已经 callback 出去。
  bool committed = false;
  // 提交后是否继续监视断连（有泵的远程流为真）。
  bool keep_watch = false;
  // 泵已结束，监视器可以撤了。
  std::atomic<bool> watch_done{false};
  // 上游流与移交点由 worker 登记、监视器读取；weak_ptr 的赋值不是
  // 线程安全的，所以统一在 mutex 下读写。
  std::weak_ptr<ByteStream> upstream;
  std::weak_ptr<StreamHandoff> handoff;

  void set_upstream(const std::shared_ptr<ByteStream> &stream) {
    std::lock_guard<std::mutex> lock(mutex);
    upstream = stream;
  }

  void set_handoff(const std::shared_ptr<StreamHandoff> &value) {
    std::lock_guard<std::mutex> lock(mutex);
    handoff = value;
  }
};

// 提交后不再有 setup 预算；长音频不被截止时间打断。
inline void detach_setup_deadline(const std::shared_ptr<StreamRequestState> &state) {
  if (state->cancel != nullptr) {
    state->cancel->clear_deadline();
  }
}

// 取消上游 + 唤醒泵。幂等，可从任意线程调用。
inline void abort_stream(const std::shared_ptr<StreamRequestState> &state) {
  std::shared_ptr<ByteStream> upstream;
  std::shared_ptr<StreamHandoff> handoff;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    upstream = state->upstream.lock();
    handoff = state->handoff.lock();
  }
  if (upstream != nullptr) {
    upstream->cancel();
  }
  if (handoff != nullptr) {
    handoff->abort();
  }
}

// setup 超时的最小响应体：与阻塞 API 池的 504 同形。
inline ResponsePtr setup_timeout_response() {
  return http_server::textResponse(
      504, "{\"code\":\"Timeout\",\"message\":\"stream setup timed out\"}",
      "application/json; charset=utf-8");
}

// setup 被取消时的响应：超时回 504，断连不回。
//
// 先走 should_stop()：deadline 是惰性判定的，只有它才会把到期写成
// Deadline 原因；先到者优先，所以断连之后再到期也不会变成 504。
inline ResponsePtr setup_stop_response(const std::shared_ptr<StreamRequestState> &state) {
  if (state->cancel == nullptr || !state->cancel->should_stop()) {
    return nullptr;
  }
  if (state->cancel->reason() == media_library::StopReason::Deadline) {
    return setup_timeout_response();
  }
  return nullptr;
}

// 收尾 setup 并（可选地）交出响应。恰好一次：worker 与监视器谁先到谁赢。
//
// response 为空表示不回响应（客户端已断开）。交出响应即进入推流：清除
// setup 预算；keep_watch 为真时保留监视器，只检测断连。
// 返回 false 表示已有人抢先收尾，调用方不应再回调或推流。
inline bool finish_setup(const std::shared_ptr<StreamRequestState> &state,
                  ResponsePtr response, bool keep_watch) {
  AsyncCallback callback;
  trantor::EventLoop *loop = nullptr;
  trantor::TimerId timer = 0;
  const bool watch = response != nullptr && keep_watch;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->settled) {
      return false;
    }
    state->settled = true;
    state->committed = response != nullptr;
    state->keep_watch = watch;
    if (response) {
      callback = state->callback;
    }
    if (!watch) {
      loop = state->loop;
      state->loop = nullptr;
      timer = state->timer;
      state->timer = 0;
    }
  }
  if (loop != nullptr && timer != 0) {
    loop->invalidateTimer(timer);
  }
  if (response) {
    detach_setup_deadline(state);
    if (callback) {
      callback(response);
    }
  }
  return true;
}

// 泵结束时调用：停掉监视器。幂等。
inline void stop_watch(const std::shared_ptr<StreamRequestState> &state) {
  state->watch_done.store(true);
  trantor::EventLoop *loop = nullptr;
  trantor::TimerId timer = 0;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    loop = state->loop;
    state->loop = nullptr;
    timer = state->timer;
    state->timer = 0;
  }
  if (loop != nullptr && timer != 0) {
    loop->invalidateTimer(timer);
  }
}

} // namespace stream_detail
} // namespace stream_http

#endif // STREAM_CANCEL_H
