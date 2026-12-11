#ifndef CORE_TASK_POOL_H
#define CORE_TASK_POOL_H

#include "core/request_cancel.h"

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>

namespace musicd {

// 池中执行的任务。参数是该任务的取消令牌（默认由池创建，也可由提交方传入）：
// 工作时间超过预算时置位 StopReason::Deadline，任务在检查点自行退出。
//
// 任务可以调 arm_deadline() / refresh_deadline() 重新起算预算，语义是
// 「有进展就不算超时」；池每次在开始执行前也会先按默认预算起算一次。
using Task = std::function<void(RequestCancel &)>;

// 提交结果。QueueFull 是暂时性的（可稍后重试），Stopping 表示池已停止接收。
enum class SubmitOutcome {
  Accepted,
  QueueFull,
  Stopping,
};

// 创建选项：池的静态形态在构造时一次确定，运行期不增减 worker，
// 也不扩缩队列容量。queue_capacity 即等待队列上限（不含正在执行的任务）。
struct TaskPoolOptions {
  std::size_t workers = 1;         // 执行线程数，至少为 1
  std::size_t queue_capacity = 1;  // 等待队列容量，至少为 1
  // 单任务的默认工作时间预算：池在 worker 真正开始执行时用它起算 deadline，
  // 排队时间不计；空表示池不起算，只保留调用方自己设的截止时间。
  std::optional<std::chrono::milliseconds> default_work_timeout;
};

struct WorkOptions {
  // 任务使用的取消令牌。为空则由池为本次任务新建一个；传入的令牌由调用方
  // 持有（例如 HTTP 层在提交前就要挂断连监听、写 request attributes）。
  //
  // 令牌自带的截止时间同样会在执行开始前被池按默认预算向后推，因此提交时
  // 的绝对期限不能用来卡排队时间。
  std::shared_ptr<RequestCancel> cancel;
};

// 池的状态快照。均为单调累计或瞬时值，调用方不得假定跨调用的连续性。
struct TaskPoolStats {
  std::size_t workers = 0;   // 执行线程数
  std::size_t capacity = 0;  // 等待队列容量
  std::size_t queued = 0;    // 当前排队任务数
  std::size_t active = 0;    // 当前执行中任务数
  std::size_t completed = 0; // 正常完成的任务总数
  std::size_t rejected = 0;  // 因队满或停止而拒绝/丢弃的任务总数
  std::size_t timed_out = 0; // 执行窗口真正过期的任务总数（排队与续期不计）
};

// 通用任务池。只描述「有界队列 + 固定 worker + 工作时间预算」，
// 不感知 HTTP、请求对象或响应回调；HTTP 侧在此之上做自己的适配。
// 线程数与队列容量由 TaskPoolOptions 在创建时给定，运行期不可变。
//
// 契约：
//   - submit 不阻塞调用方；队列满立即返回 QueueFull；
//   - 任务按提交顺序进入队列，但不保证执行顺序；
//   - 每个任务的 RequestCancel 独立（除非提交方显式传入），deadline 在开始
//     执行时按默认预算起算，排队不消耗预算；
//   - 开始执行时若令牌已取消，任务直接丢弃并计入 rejected，不再执行；
//   - 超时只置位取消令牌并计数，不强杀线程，任务须协作退出；
//   - stop 停止接收新任务，排队任务计入 rejected，已在执行的任务等待完成。
class ITaskPool {
public:
  virtual ~ITaskPool() = default;

  virtual SubmitOutcome submit(Task task,
                               const WorkOptions &options = {}) = 0;

  virtual void stop() = 0;

  virtual TaskPoolStats stats() const = 0;

  virtual std::size_t workers() const = 0;
  virtual std::size_t capacity() const = 0;
};

// 创建任务池：按 options 一次拉起固定 worker，并建立有界等待队列。
// workers 与 queue_capacity 小于 1 时按 1 处理。
std::shared_ptr<ITaskPool> make_task_pool(const TaskPoolOptions &options);

} // namespace musicd

#endif // CORE_TASK_POOL_H