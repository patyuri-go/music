#include "action_pool.h"

#include <chrono>
#include <utility>
#include <vector>

namespace musicd::plugin::detail {

ActionPool::ActionPool(std::size_t workers, std::size_t queue_capacity)
    : queue_capacity_(queue_capacity == 0 ? 1 : queue_capacity) {
  const std::size_t count = workers == 0 ? 1 : workers;
  try {
    workers_.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
      workers_.emplace_back([this]() { worker_loop(); });
    }
    monitor_ = std::thread([this]() { monitor_loop(); });
  } catch (...) {
    stop();
    throw;
  }
}

ActionPool::~ActionPool() { stop(); }

ActionPoolSubmit ActionPool::submit(std::shared_ptr<ActionPoolTask> task) {
  if (!task) {
    return ActionPoolSubmit::Stopping;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  if (stopping_) {
    return ActionPoolSubmit::Stopping;
  }
  if (queue_.size() >= queue_capacity_) {
    return ActionPoolSubmit::QueueFull;
  }
  const std::uint64_t id = next_id_++;
  tasks_[id] = task;
  queue_.push_back(Entry{id, std::move(task)});
  worker_cv_.notify_one();
  return ActionPoolSubmit::Accepted;
}

void ActionPool::worker_loop() {
  while (true) {
    std::shared_ptr<ActionPoolTask> task;
    std::uint64_t id = 0;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      worker_cv_.wait(lock, [this]() { return stopping_ || !queue_.empty(); });
      if (queue_.empty()) {
        if (stopping_) {
          break;
        }
        continue;
      }
      Entry entry = std::move(queue_.front());
      queue_.pop_front();
      id = entry.id;
      task = std::move(entry.task);
    }

    const bool already_stopped =
        !task || (task->cancel && task->cancel->should_stop());
    if (already_stopped) {
      claim_abort(task, false);
    } else {
      try {
        if (task->run) {
          task->run();
        }
      } catch (...) {
        claim_abort(task, false);
      }
    }

    {
      std::lock_guard<std::mutex> lock(mutex_);
      tasks_.erase(id);
    }
    monitor_cv_.notify_all();
  }
}

void ActionPool::monitor_loop() {
  std::unique_lock<std::mutex> lock(mutex_);
  while (true) {
    monitor_cv_.wait_for(lock, std::chrono::milliseconds(10),
                         [this]() { return stopping_; });
    if (stopping_) {
      return;
    }

    // 排队期间被取消的任务直接移出队列，既不执行 Lua，也立即释放队列槽位。
    std::vector<std::shared_ptr<ActionPoolTask>> aborts;
    for (auto it = queue_.begin(); it != queue_.end();) {
      if (it->task && it->task->cancel && it->task->cancel->should_stop()) {
        tasks_.erase(it->id);
        aborts.push_back(std::move(it->task));
        it = queue_.erase(it);
      } else {
        ++it;
      }
    }
    // 正在执行的任务：取消后由工作线程在 call_lua 检查点退出，但响应可以
    // 提前由监控线程完成，避免 worker 卡在 Lua 里时客户端一直等待。
    for (auto &pair : tasks_) {
      if (pair.second && pair.second->cancel &&
          pair.second->cancel->should_stop()) {
        aborts.push_back(pair.second);
      }
    }

    lock.unlock();
    for (auto &task : aborts) {
      claim_abort(task, false);
    }
    lock.lock();
  }
}

void ActionPool::claim_abort(const std::shared_ptr<ActionPoolTask> &task,
                             bool plugin_closed) noexcept {
  if (!task || task->abort_claimed.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  if (!task->abort) {
    return;
  }
  try {
    task->abort(plugin_closed);
  } catch (...) {
    // abort 只负责收敛响应；异常不得穿过池线程。
  }
}

void ActionPool::cancel_plugin(const std::string &plugin_id) {
  std::vector<std::shared_ptr<ActionPoolTask>> collected;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = queue_.begin(); it != queue_.end();) {
      if (it->task && it->task->plugin_id == plugin_id) {
        tasks_.erase(it->id);
        collected.push_back(std::move(it->task));
        it = queue_.erase(it);
      } else {
        ++it;
      }
    }
    for (auto it = tasks_.begin(); it != tasks_.end();) {
      if (it->second && it->second->plugin_id == plugin_id) {
        collected.push_back(it->second);
        it = tasks_.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (auto &task : collected) {
    // 先收敛响应再置取消信号：否则 worker 观察到取消后会以“客户端已断开”
    // 结束任务并丢弃 responder，抢先于这里返回 499 的 abort。
    claim_abort(task, true);
    if (task->cancel) {
      task->cancel->cancel(StopReason::ClientGone);
    }
  }
  worker_cv_.notify_all();
  monitor_cv_.notify_all();
}

void ActionPool::cancel_all(bool plugin_closed) {
  std::vector<std::shared_ptr<ActionPoolTask>> collected;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    collected.reserve(queue_.size() + tasks_.size());
    for (auto &entry : queue_) {
      tasks_.erase(entry.id);
      if (entry.task) {
        collected.push_back(std::move(entry.task));
      }
    }
    queue_.clear();
    for (auto &pair : tasks_) {
      if (pair.second) {
        collected.push_back(pair.second);
      }
    }
    tasks_.clear();
  }
  for (auto &task : collected) {
    if (!task) {
      continue;
    }
    // 与 cancel_plugin 相同：先完成 abort 响应，再唤醒等待中的 worker。
    claim_abort(task, plugin_closed);
    if (task->cancel) {
      task->cancel->cancel(StopReason::ClientGone);
    }
  }
}

void ActionPool::stop() noexcept {
  {
    std::lock_guard<std::mutex> guard(stop_mutex_);
    if (stopped_) {
      return;
    }
    stopped_ = true;
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    stopping_ = true;
  }
  cancel_all(true);
  worker_cv_.notify_all();
  monitor_cv_.notify_all();

  const std::thread::id self = std::this_thread::get_id();
  if (monitor_.joinable()) {
    if (monitor_.get_id() == self) {
      monitor_.detach();
    } else {
      monitor_.join();
    }
  }
  for (auto &worker : workers_) {
    if (!worker.joinable()) {
      continue;
    }
    if (worker.get_id() == self) {
      worker.detach();
    } else {
      worker.join();
    }
  }
}

} // namespace musicd::plugin::detail
