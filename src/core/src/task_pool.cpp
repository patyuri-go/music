#include "core/task_pool.h"

#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace musicd {
namespace {

struct Job {
  Task task;
  std::shared_ptr<RequestCancel> cancel;
};

// 固定 worker + 有界等待队列。
//
// 计时只发生在 worker 里：出队后先按默认预算给令牌起算一次，排队时间因此不
// 消耗预算；任务返回后再看令牌是否过窗，用于 timed_out 计数。
// stop() 必须在池外线程调用（例如进程收尾），任务内调用会等待自己。
class TaskPoolImpl final : public ITaskPool {
public:
  explicit TaskPoolImpl(const TaskPoolOptions &options)
      : workers_(std::max<std::size_t>(1, options.workers)),
        capacity_(std::max<std::size_t>(1, options.queue_capacity)) {
    if (options.default_work_timeout.has_value()) {
      budget_ms_ =
          std::max<std::int64_t>(0, options.default_work_timeout->count());
    }
    threads_.reserve(workers_);
    for (std::size_t i = 0; i < workers_; ++i) {
      threads_.emplace_back([this] { worker_loop(); });
    }
  }

  ~TaskPoolImpl() override { stop(); }

  SubmitOutcome submit(Task task, const WorkOptions &options) override {
    if (!task) {
      // 空任务没有可执行的闭包，直接当作已接受并丢弃，不占用队列名额。
      return SubmitOutcome::Accepted;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) {
      ++rejected_;
      return SubmitOutcome::Stopping;
    }
    if (queue_.size() >= capacity_) {
      ++rejected_;
      return SubmitOutcome::QueueFull;
    }
    queue_.push_back(Job{std::move(task), options.cancel});
    ready_.notify_one();
    return SubmitOutcome::Accepted;
  }

  void stop() override {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!stopping_) {
        stopping_ = true;
        // 排队任务不再执行，统一计入 rejected；已在执行的任务等它跑完。
        rejected_ += queue_.size();
        queue_.clear();
      }
    }
    ready_.notify_all();
    join_threads();
  }

  TaskPoolStats stats() const override {
    std::lock_guard<std::mutex> lock(mutex_);
    TaskPoolStats out;
    out.workers = workers_;
    out.capacity = capacity_;
    out.queued = queue_.size();
    out.active = active_;
    out.completed = completed_;
    out.rejected = rejected_;
    out.timed_out = timed_out_;
    return out;
  }

  std::size_t workers() const override { return workers_; }
  std::size_t capacity() const override { return capacity_; }

private:
  void worker_loop() {
    for (;;) {
      Job job;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        ready_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
        if (queue_.empty()) {
          return; // 已停止且队列排空。
        }
        job = std::move(queue_.front());
        queue_.pop_front();
        ++active_;
      }
      run(std::move(job));
    }
  }

  void run(Job job) {
    std::shared_ptr<RequestCancel> cancel = std::move(job.cancel);
    if (cancel == nullptr) {
      cancel = std::make_shared<RequestCancel>();
    }

    // 提交前就取消的任务不再执行，直接丢弃并计入 rejected。
    const bool aborted = cancel->stopped();
    if (!aborted && budget_ms_ > 0) {
      cancel->arm_deadline(budget_ms_);
    }
    if (!aborted && job.task) {
      try {
        job.task(*cancel);
      } catch (...) {
        // 任务异常不能带走 worker；按「已返回」记账，池继续工作。
      }
    }

    const StopReason reason = cancel->reason();
    const bool deadline_hit =
        reason == StopReason::Deadline ||
        (reason == StopReason::None && cancel->expired());

    std::lock_guard<std::mutex> lock(mutex_);
    --active_;
    if (aborted) {
      ++rejected_;
    } else if (deadline_hit) {
      ++timed_out_;
    } else {
      ++completed_;
    }
  }

  void join_threads() {
    std::lock_guard<std::mutex> lock(join_mutex_);
    if (joined_) {
      return;
    }
    joined_ = true;
    for (std::thread &thread : threads_) {
      if (thread.joinable()) {
        thread.join();
      }
    }
  }

  const std::size_t workers_;
  const std::size_t capacity_;
  std::int64_t budget_ms_ = 0;

  mutable std::mutex mutex_;
  std::condition_variable ready_;
  std::deque<Job> queue_;
  bool stopping_ = false;

  std::mutex join_mutex_;
  bool joined_ = false;
  std::vector<std::thread> threads_;

  std::size_t active_ = 0;
  std::size_t completed_ = 0;
  std::size_t rejected_ = 0;
  std::size_t timed_out_ = 0;
};

} // namespace

std::shared_ptr<ITaskPool> make_task_pool(const TaskPoolOptions &options) {
  return std::make_shared<TaskPoolImpl>(options);
}

} // namespace musicd