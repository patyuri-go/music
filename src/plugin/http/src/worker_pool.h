#ifndef PLUGIN_HTTP_WORKER_POOL_H
#define PLUGIN_HTTP_WORKER_POOL_H

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace musicd::plugin {

// 全宿主共享的 HTTP 工作线程池。工作线程只运行阻塞的传输任务，
// 不接触任何 lua_State。
class HttpWorkerPool {
public:
  explicit HttpWorkerPool(std::size_t threads);
  ~HttpWorkerPool();

  HttpWorkerPool(const HttpWorkerPool &) = delete;
  HttpWorkerPool &operator=(const HttpWorkerPool &) = delete;

  bool submit(std::function<void()> task);
  void stop() noexcept;

private:
  void worker_loop();
  void stop_impl(bool join);

  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<std::function<void()>> queue_;
  std::vector<std::thread> workers_;
  bool stopping_ = false;
};

} // namespace musicd::plugin

#endif // PLUGIN_HTTP_WORKER_POOL_H
