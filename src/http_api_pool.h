#ifndef HTTP_API_POOL_H
#define HTTP_API_POOL_H

#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

namespace http_api_pool {

// 只承接会阻塞的 API handler（搜索、歌单、详情、歌词等）。
//
// 与音频/封面池隔离：慢的元数据查询不会挤占字节流的线程，反之亦然。
// 队列满时 submit() 立即返回 false，由 HTTP 层回 503；提交者永远不阻塞。
class Pool {
public:
  Pool(int workers, int capacity);
  ~Pool();

  Pool(const Pool &) = delete;
  Pool &operator=(const Pool &) = delete;

  bool submit(std::function<void()> task);

  // 停止接收新任务并等待正在执行的任务结束；排队中的任务被丢弃。
  void stop();

  std::size_t queued() const;
  int workers() const { return workers_; }
  bool stopping() const;

private:
  void loop();

  const int workers_;
  const std::size_t capacity_;
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::queue<std::function<void()>> tasks_;
  std::vector<std::thread> threads_;
  bool stopping_ = false;
};

} // namespace http_api_pool

#endif // HTTP_API_POOL_H
