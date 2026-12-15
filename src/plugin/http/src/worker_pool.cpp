#include "worker_pool.h"

#include <utility>

namespace musicd::plugin {

HttpWorkerPool::HttpWorkerPool(std::size_t threads) {
  if (threads == 0) {
    threads = 1;
  }
  workers_.reserve(threads);
  try {
    for (std::size_t i = 0; i < threads; ++i) {
      workers_.emplace_back([this] { worker_loop(); });
    }
  } catch (...) {
    stop_impl(true);
    throw;
  }
}

HttpWorkerPool::~HttpWorkerPool() {
  stop_impl(true);
}

bool HttpWorkerPool::submit(std::function<void()> task) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) {
      return false;
    }
    queue_.push_back(std::move(task));
  }
  cv_.notify_one();
  return true;
}

void HttpWorkerPool::stop_impl(bool join) {
  std::deque<std::function<void()>> dropped;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stopping_ = true;
    dropped.swap(queue_);
  }
  cv_.notify_all();
  if (join) {
    for (std::thread &worker : workers_) {
      if (worker.joinable()) {
        worker.join();
      }
    }
    workers_.clear();
  }
}

void HttpWorkerPool::stop() noexcept {
  try {
    stop_impl(true);
  } catch (...) {
  }
}

void HttpWorkerPool::worker_loop() {
  for (;;) {
    std::function<void()> task;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      cv_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
      if (stopping_) {
        return;
      }
      task = std::move(queue_.front());
      queue_.pop_front();
    }
    try {
      task();
    } catch (...) {
      // 单个传输任务异常不能终止工作线程。
    }
  }
}

} // namespace musicd::plugin
