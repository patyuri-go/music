#ifndef CORE_REQUEST_CANCEL_H
#define CORE_REQUEST_CANCEL_H

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>

namespace musicd {

// 返回 true 表示调用方已放弃（断连或请求预算耗尽），传输应立即中止。
using CancelHook = std::function<bool()>;

// 请求为什么停止。None 表示仍在进行。
//
// 取消令牌只表达「是否放弃」和「为什么放弃」，不负责执行回调：
// 每个耗时路径在检查点读取它，自己决定如何退出。
enum class StopReason { None, ClientGone, Deadline };

std::int64_t monotonic_ms();

// 每个 HTTP 请求一个，由 API 层创建、随 CallContext 传到最末尾。
//
// * 单向、单调：一旦置位就不再回退；
// * 首个原因获胜：断连与超时几乎同时发生时保留先到的那个；
// * 任意线程可调用；原子变量用 relaxed 语义即可——它只传递一个信号，
//   不保护任何数据；
// * deadline 创建后不可变，`should_stop()` 在过期时惰性转成 Deadline，
//   这样没有定时器的阻塞段也能在检查点发现超时。
class RequestCancel {
public:
  explicit RequestCancel(std::optional<std::int64_t> deadline_ms = std::nullopt)
      : deadline_(deadline_ms.value_or(kNoDeadline)) {}

  // 返回是否由本次调用置位。幂等。
  bool cancel(StopReason why) const noexcept {
    if (why == StopReason::None) {
      return false;
    }
    StopReason expected = StopReason::None;
    return reason_.compare_exchange_strong(expected, why,
                                           std::memory_order_relaxed);
  }

  StopReason reason() const noexcept {
    return reason_.load(std::memory_order_relaxed);
  }

  bool stopped() const noexcept { return reason() != StopReason::None; }

  std::optional<std::int64_t> deadline() const noexcept {
    const std::int64_t value = deadline_.load(std::memory_order_relaxed);
    if (value == kNoDeadline) {
      return std::nullopt;
    }
    return value;
  }

  bool expired() const noexcept {
    const std::int64_t value = deadline_.load(std::memory_order_relaxed);
    return value != kNoDeadline && monotonic_ms() >= value;
  }

  // 清除截止时间：用于「setup 已完成、响应已提交」的切点。
  //
  // 单向操作：只能清除，不能延长或改期。清除后即使之前设过 deadline，
  // 也不再因时间推进而转成 Deadline —— 长音频不会被 setup 预算截断。
  void clear_deadline() noexcept {
    deadline_.store(kNoDeadline, std::memory_order_relaxed);
  }

  // 统一检查点：先看已取消，再懒判截止时间。
  bool should_stop() const noexcept {
    if (stopped()) {
      return true;
    }
    if (expired()) {
      cancel(StopReason::Deadline);
      return true;
    }
    return false;
  }

private:
  static constexpr std::int64_t kNoDeadline = -1;

  // 逻辑上只写一次；用 mutable 让 const 上下文（CallContext 的 const 引用）
  // 也能做惰性 deadline 判定。
  mutable std::atomic<StopReason> reason_{StopReason::None};
  // -1 表示无截止时间；只允许创建时设置、之后清除，不延长。
  std::atomic<std::int64_t> deadline_;
};

inline std::int64_t monotonic_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

} // namespace musicd

namespace media_library {
using musicd::CancelHook;
using musicd::RequestCancel;
using musicd::StopReason;
using musicd::monotonic_ms;
} // namespace media_library

#endif // CORE_REQUEST_CANCEL_H
