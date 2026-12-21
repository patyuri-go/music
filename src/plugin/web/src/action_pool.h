#ifndef PLUGIN_WEB_ACTION_POOL_H
#define PLUGIN_WEB_ACTION_POOL_H

#include "core/request_cancel.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace musicd::plugin::detail {

// 一次 action 执行任务。run/abort 都不得在池锁内调用。
struct ActionPoolTask {
  std::string plugin_id;
  std::shared_ptr<RequestCancel> cancel;
  std::function<void()> run;
  std::function<void(bool plugin_closed)> abort;
  std::atomic<bool> abort_claimed{false};
};

enum class ActionPoolSubmit { Accepted, QueueFull, Stopping };

// 独立于 http_api_pool 的全局有界插件 action 池。
// 额外监控线程负责在排队/执行期间观察取消与 deadline，且不触碰 Lua。
class ActionPool {
public:
  ActionPool(std::size_t workers, std::size_t queue_capacity);
  ~ActionPool();

  ActionPool(const ActionPool &) = delete;
  ActionPool &operator=(const ActionPool &) = delete;

  ActionPoolSubmit submit(std::shared_ptr<ActionPoolTask> task);
  void cancel_plugin(const std::string &plugin_id);
  void stop() noexcept;

private:
  struct Entry {
    std::uint64_t id = 0;
    std::shared_ptr<ActionPoolTask> task;
  };

  void worker_loop();
  void monitor_loop();
  void claim_abort(const std::shared_ptr<ActionPoolTask> &task,
                   bool plugin_closed) noexcept;
  void cancel_all(bool plugin_closed);

  std::size_t queue_capacity_;
  std::mutex stop_mutex_;
  bool stopped_ = false;
  mutable std::mutex mutex_;
  std::condition_variable worker_cv_;
  std::condition_variable monitor_cv_;
  std::deque<Entry> queue_;
  std::unordered_map<std::uint64_t, std::shared_ptr<ActionPoolTask>> tasks_;
  std::uint64_t next_id_ = 1;
  bool stopping_ = false;
  std::vector<std::thread> workers_;
  std::thread monitor_;
};

} // namespace musicd::plugin::detail

#endif // PLUGIN_WEB_ACTION_POOL_H
