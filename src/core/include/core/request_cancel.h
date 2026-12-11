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
// * deadline 只向前：可以重新起算（arm_deadline / refresh_deadline），但不会
//   被缩短；`should_stop()` 在过期时惰性转成 Deadline，这样没有定时器的阻塞段
//   也能在检查点发现超时。
class RequestCancel {
public:
  explicit RequestCancel(std::optional<std::int64_t> deadline_ms = std::nullopt)
      : deadline_(deadline_ms.value_or(kNoDeadline)) {
    if (deadline_ms.has_value()) {
      const std::int64_t remaining = *deadline_ms - monotonic_ms();
      budget_.store(remaining > 0 ? remaining : 0, std::memory_order_relaxed);
    }
  }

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

  // 从当前时刻重新起算一个执行预算：deadline = now + budget_ms。
  //
  // 语义是「活动即续期」：调用方在检查点（例如每次读到了数据）刷新起点，
  // 长任务只要有进展就不会被判超时；排队期间不消耗预算，因为池是在任务真正
  // 开始执行时才调这里。
  //
  // 只向前：新 deadline 不早于现有 deadline。已取消（stopped）、budget_ms <= 0
  // 或本次不产生更晚的 deadline 时返回 false 且不改动任何状态。
  bool arm_deadline(std::int64_t budget_ms) noexcept {
    if (budget_ms <= 0 || stopped()) {
      return false;
    }
    const std::int64_t target = monotonic_ms() + budget_ms;
    const std::int64_t current = deadline_.load(std::memory_order_relaxed);
    if (current != kNoDeadline && target <= current) {
      return false;
    }
    budget_.store(budget_ms, std::memory_order_relaxed);
    deadline_.store(target, std::memory_order_relaxed);
    return true;
  }

  // 用上次 arm_deadline 记下的预算再刷一次起点。没有预算或无法向后推返回 false。
  bool refresh_deadline() noexcept {
    const std::int64_t budget = budget_.load(std::memory_order_relaxed);
    if (budget == kNoBudget) {
      return false;
    }
    return arm_deadline(budget);
  }

  // 清除截止时间：用于「setup 已完成、响应已提交」的切点。
  //
  // 单向操作：只能清除，不能延长或改期。清除后即使之前设过 deadline，
  // 也不再因时间推进而转成 Deadline —— 长音频不会被 setup 预算截断。
  // 预算一并清掉，之后 refresh_deadline() 变成 no-op。
  void clear_deadline() noexcept {
    deadline_.store(kNoDeadline, std::memory_order_relaxed);
    budget_.store(kNoBudget, std::memory_order_relaxed);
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
  static constexpr std::int64_t kNoBudget = -1;

  // 逻辑上只写一次；用 mutable 让 const 上下文（CallContext 的 const 引用）
  // 也能做惰性 deadline 判定。
  mutable std::atomic<StopReason> reason_{StopReason::None};
  // -1 表示无截止时间；只向前推进，不能缩短。
  std::atomic<std::int64_t> deadline_;
  // 上次设 deadline 用的预算（毫秒），供 refresh_deadline() 复用；-1 表示未设定。
  std::atomic<std::int64_t> budget_{kNoBudget};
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
