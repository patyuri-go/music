#include "http_api_pool.h"

#include <utility>

namespace http_api_pool {

Pool::Pool(int workers, int capacity)
    : workers_(workers > 0 ? workers : 1),
      capacity_(capacity > 0 ? static_cast<std::size_t>(capacity) : 1) {
  threads_.reserve(static_cast<std::size_t>(workers_));
  for (int i = 0; i < workers_; ++i) {
    threads_.emplace_back([this] { loop(); });
  }
}

Pool::~Pool() { stop(); }

bool Pool::submit(std::function<void()> task) {
  if (!task) {
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_ || tasks_.size() >= capacity_) {
      return false;
    }
    tasks_.push(std::move(task));
  }
  cv_.notify_one();
  return true;
}

void Pool::stop() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stopping_ = true;
  }
  cv_.notify_all();
  for (std::thread &thread : threads_) {
    if (thread.joinable()) {
      thread.join();
    }
  }
  threads_.clear();
  // run() 返回后入站请求已经结束；还排队的任务不再执行，避免在依赖
  // 已经拆掉之后继续访问媒体库/数据库。
  std::queue<std::function<void()>> discarded;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    std::swap(tasks_, discarded);
  }
}

std::size_t Pool::queued() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return tasks_.size();
}

bool Pool::stopping() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return stopping_;
}

void Pool::loop() {
  for (;;) {
    std::function<void()> task;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      cv_.wait(lock, [this] { return stopping_ || !tasks_.empty(); });
      // 停止后不再取新任务：排队中的任务由 stop() 统一丢弃。
      if (stopping_) {
        return;
      }
      task = std::move(tasks_.front());
      tasks_.pop();
    }
    task();
  }
}

} // namespace http_api_pool
