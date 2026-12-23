#ifndef CORE_REQUEST_CANCEL_H
#define CORE_REQUEST_CANCEL_H

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

namespace musicd {

// 返回 true 表示调用方已放弃（断连或请求预算耗尽），传输应立即中止。
using CancelHook = std::function<bool()>;

// 请求为什么停止。None 表示仍在进行。
//
// 取消令牌表达「是否放弃」和「为什么放弃」，并允许等待方订阅首次取消，
// 以便从阻塞等待中被唤醒（而不是轮询）。每个耗时路径仍由自己决定如何退出。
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
//   也能在检查点发现超时；
// * 首次取消会通知已注册的 on_cancel 回调，回调异常被吞掉，不传播给 cancel 调用方。
class RequestCancel {
private:
  struct Entry;
  struct State;

public:
  // on_cancel 返回的 move-only RAII 订阅句柄。析构/重置时自动注销；
  // 若回调已经在另一个线程执行，会等待它返回后才结束。
  class Subscription {
  public:
    Subscription();
    Subscription(Subscription &&other) noexcept;
    Subscription &operator=(Subscription &&other) noexcept;
    Subscription(const Subscription &) = delete;
    Subscription &operator=(const Subscription &) = delete;
    ~Subscription();

    void reset() noexcept;
    explicit operator bool() const noexcept;

  private:
    friend class RequestCancel;

    Subscription(std::weak_ptr<State> state, std::shared_ptr<Entry> entry) noexcept;

    std::weak_ptr<State> state_;
    std::shared_ptr<Entry> entry_;
  };

  explicit RequestCancel(std::optional<std::int64_t> deadline_ms = std::nullopt);
  ~RequestCancel();
  RequestCancel(const RequestCancel &) = delete;
  RequestCancel &operator=(const RequestCancel &) = delete;

  // 返回是否由本次调用置位。幂等。首次置位时在释放内部锁后逐个执行订阅回调；
  // 回调异常被吞掉，保证本函数 noexcept。
  bool cancel(StopReason why) const noexcept;

  // 注册首次取消通知。回调在注册线程（若已取消）或触发 cancel 的线程上执行；
  // 注册时若已取消，立即同步调用一次并返回空句柄。
  Subscription on_cancel(std::function<void()> callback) const;

  StopReason reason() const noexcept;
  bool stopped() const noexcept;
  std::optional<std::int64_t> deadline() const noexcept;
  bool expired() const noexcept;

  // 从当前时刻重新起算一个执行预算：deadline = now + budget_ms。
  //
  // 语义是「活动即续期」：调用方在检查点（例如每次读到了数据）刷新起点，
  // 长任务只要有进展就不会被判超时；排队期间不消耗预算，因为池是在任务真正
  // 开始执行时才调这里。
  //
  // 只向前：新 deadline 不早于现有 deadline。已取消（stopped）、budget_ms <= 0
  // 或本次不产生更晚的 deadline 时返回 false 且不改动任何状态。
  bool arm_deadline(std::int64_t budget_ms) noexcept;

  // 用上次 arm_deadline 记下的预算再刷一次起点。没有预算或无法向后推返回 false。
  bool refresh_deadline() noexcept;

  // 清除截止时间：用于「setup 已完成、响应已提交」的切点。
  //
  // 单向操作：只能清除，不能延长或改期。清除后即使之前设过 deadline，
  // 也不再因时间推进而转成 Deadline —— 长音频不会被 setup 预算截断。
  // 预算一并清掉，之后 refresh_deadline() 变成 no-op。
  void clear_deadline() noexcept;

  // 统一检查点：先看已取消，再懒判截止时间。
  bool should_stop() const noexcept;

private:
  void dispatch_cancelled() const noexcept;

  // 逻辑上只写一次；用 mutable 让 const 上下文（CallContext 的 const 引用）
  // 也能做惰性 deadline 判定。
  mutable std::atomic<StopReason> reason_;
  // -1 表示无截止时间；只向前推进，不能缩短。
  std::atomic<std::int64_t> deadline_;
  // 上次设 deadline 用的预算（毫秒），供 refresh_deadline() 复用；-1 表示未设定。
  std::atomic<std::int64_t> budget_;
  // 订阅表；Subscription 只保留 weak_ptr，取消发生时先摘出条目再调用回调，
  // 避免持内部锁重入。
  std::shared_ptr<State> state_;
};

} // namespace musicd

namespace media_library {
using musicd::CancelHook;
using musicd::RequestCancel;
using musicd::StopReason;
using musicd::monotonic_ms;
} // namespace media_library

#endif // CORE_REQUEST_CANCEL_H
