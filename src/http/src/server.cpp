#include "http/server.h"

#include "core/error.h"
#include "core/request_cancel.h"
#include "core/task_pool.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace http_server {
namespace {

int hexValue(char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  return -1;
}

// query 的百分号解码：'+' 视为空格（与 application/x-www-form-urlencoded 一致）。
std::string decodeComponent(const std::string &in, bool plus_is_space) {
  std::string out;
  out.reserve(in.size());
  for (std::size_t i = 0; i < in.size(); ++i) {
    const char c = in[i];
    if (plus_is_space && c == '+') {
      out.push_back(' ');
      continue;
    }
    if (c == '%' && i + 2 < in.size()) {
      const int hi = hexValue(in[i + 1]);
      const int lo = hexValue(in[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
        continue;
      }
    }
    out.push_back(c);
  }
  return out;
}

// ------------------------------------------------------------------ API 池

std::mutex g_pool_mutex;
std::shared_ptr<musicd::ITaskPool> g_request_pool;

constexpr const char *kCancelAttribute = "musicd.request_cancel";

ResponsePtr minimal_error(int status, media_library::ErrorCode code,
                          const char *message, bool retry_after = false) {
  std::string body = "{\"code\":\"";
  body.append(media_library::error_code_name(code));
  body.append("\",\"message\":\"");
  body.append(message);
  body.append("\"}");
  auto response =
      textResponse(status, std::move(body), "application/json; charset=utf-8");
  if (retry_after) {
    response->addHeader("Retry-After", "1");
  }
  return response;
}

ResponsePtr timeout_response() {
  return minimal_error(504, media_library::ErrorCode::Timeout,
                       "request deadline exceeded");
}

ResponsePtr busy_response() {
  return minimal_error(503, media_library::ErrorCode::ProviderUnavailable,
                       "request pool is full", true);
}

ResponsePtr internal_response() {
  return minimal_error(500, media_library::ErrorCode::Internal,
                       "internal server error");
}

struct BlockingState {
  std::shared_ptr<media_library::RequestCancel> cancel;
  std::weak_ptr<trantor::TcpConnection> connection;
  trantor::EventLoop *loop = nullptr;
  trantor::TimerId timer = 0;
  std::mutex mutex;
  bool done = false;
  std::function<void(const ResponsePtr &)> callback;
};

// 恰好一次：先置 done，再取消 timer，最后在锁外回调。
// 断连时 response 为空：Drogon 的连接已经没了，不再调用业务 callback
// （其包装层会无条件解引用响应），只释放闭包；定时器先到则回 504。
void finish_blocking(const std::shared_ptr<BlockingState> &state,
                     ResponsePtr response) {
  std::function<void(const ResponsePtr &)> callback;
  trantor::EventLoop *loop = nullptr;
  trantor::TimerId timer = 0;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->done) {
      return;
    }
    state->done = true;
    callback = std::move(state->callback);
    loop = state->loop;
    state->loop = nullptr;
    timer = state->timer;
    state->timer = 0;
  }
  if (loop != nullptr && timer != 0) {
    loop->invalidateTimer(timer);
  }
  if (callback && response) {
    callback(response);
  }
}

void arm_disconnect_timer(const std::shared_ptr<BlockingState> &state) {
  const std::shared_ptr<trantor::TcpConnection> connection =
      state->connection.lock();
  if (!connection) {
    return;
  }
  trantor::EventLoop *loop = connection->getLoop();
  if (loop == nullptr) {
    return;
  }

  std::weak_ptr<BlockingState> weak = state;
  const trantor::TimerId id = loop->runEvery(0.05, [weak]() {
    const std::shared_ptr<BlockingState> current = weak.lock();
    if (!current) {
      return;
    }
    {
      std::lock_guard<std::mutex> lock(current->mutex);
      if (current->done) {
        return;
      }
    }

    // connected() 只能在本连接的 IO 线程读；timer 就挂在同一个 loop 上。
    const std::shared_ptr<trantor::TcpConnection> conn =
        current->connection.lock();
    if (!conn || !conn->connected()) {
      if (current->cancel->cancel(media_library::StopReason::ClientGone)) {
        LOG_DEBUG << "client disconnected before response";
      }
      finish_blocking(current, nullptr);
      return;
    }

    // 先显式置位再取原因，保证 warn 只在首次到期时记一次。
    if (current->cancel->expired()) {
      if (current->cancel->cancel(media_library::StopReason::Deadline)) {
        LOG_WARN << "request deadline exceeded";
      }
    }
    if (current->cancel->should_stop()) {
      if (current->cancel->reason() == media_library::StopReason::Deadline) {
        finish_blocking(current, timeout_response());
      } else {
        finish_blocking(current, nullptr);
      }
    }
  });

  // timer 可能已经触发并完成（极端调度），此时立即撤销。
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->done) {
      loop->invalidateTimer(id);
      return;
    }
    state->loop = loop;
    state->timer = id;
  }
}

ResponsePtr stop_response(media_library::StopReason reason) {
  return reason == media_library::StopReason::Deadline ? timeout_response()
                                                       : nullptr;
}

} // namespace

ResponsePtr textResponse(int code, std::string body, std::string content_type) {
  auto res = drogon::HttpResponse::newHttpResponse();
  res->setStatusCode(static_cast<drogon::HttpStatusCode>(code));
  res->setContentTypeString(content_type);
  res->setBody(std::move(body));
  return res;
}

Query::Query(const RequestPtr &req) {
  if (!req) {
    return;
  }
  const std::string &raw = req->query();
  std::size_t pos = 0;
  while (pos <= raw.size() && !raw.empty()) {
    const std::size_t amp = raw.find('&', pos);
    const std::size_t end = amp == std::string::npos ? raw.size() : amp;
    if (end > pos) {
      const std::string piece = raw.substr(pos, end - pos);
      const std::size_t eq = piece.find('=');
      QueryParam param;
      if (eq == std::string::npos) {
        param.key = decodeComponent(piece, true);
      } else {
        param.key = decodeComponent(piece.substr(0, eq), true);
        param.value = decodeComponent(piece.substr(eq + 1), true);
      }
      params_.push_back(std::move(param));
    }
    if (amp == std::string::npos) {
      break;
    }
    pos = amp + 1;
  }
}

namespace {

bool sameKey(const std::string &a, const std::string &b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.size(); ++i) {
    const char x = a[i] >= 'A' && a[i] <= 'Z' ? static_cast<char>(a[i] - 'A' + 'a')
                                             : a[i];
    const char y = b[i] >= 'A' && b[i] <= 'Z' ? static_cast<char>(b[i] - 'A' + 'a')
                                             : b[i];
    if (x != y) {
      return false;
    }
  }
  return true;
}

} // namespace

std::optional<std::string> Query::get(const std::string &key) const {
  for (const QueryParam &param : params_) {
    if (sameKey(param.key, key)) {
      return param.value;
    }
  }
  return std::nullopt;
}

std::string Query::getOr(const std::string &key,
                         const std::string &fallback) const {
  const std::optional<std::string> value = get(key);
  return value.has_value() ? *value : fallback;
}

bool Query::has(const std::string &key) const {
  for (const QueryParam &param : params_) {
    if (sameKey(param.key, key)) {
      return true;
    }
  }
  return false;
}

std::vector<std::string> Query::list(const std::string &key) const {
  std::vector<std::string> out;
  for (const QueryParam &param : params_) {
    if (sameKey(param.key, key)) {
      out.push_back(param.value);
    }
  }
  return out;
}

std::string portPrefix(int port) {
  return "/__musicd_" + std::to_string(port);
}

void installPortRouting() {
  drogon::app().registerPreRoutingAdvice([](const RequestPtr &req) {
    if (!req) {
      return;
    }
    const std::string path = req->path();
    // 已经带前缀就不再叠加（防止内部转发被二次改写）。
    if (path.rfind("/__musicd_", 0) == 0) {
      return;
    }
    const int port = static_cast<int>(req->localAddr().toPort());
    // path 是原始（未解码）字符串，setPath 默认会重新编码，必须先关掉。
    req->setPathEncode(false);
    req->setPath(portPrefix(port) + path);
  });
}

void installErrorPages() {
  drogon::app().setCustomErrorHandler(
      [](drogon::HttpStatusCode code, const RequestPtr &) {
        auto res = drogon::HttpResponse::newHttpResponse();
        res->setStatusCode(code);
        res->setContentTypeString("application/json; charset=utf-8");
        res->setBody("{\"erro\":true}");
        return res;
      });
}

void listen(int port) { drogon::app().addListener("0.0.0.0", port); }

void setWorkerThreads(std::size_t count) {
  drogon::app().setThreadNum(static_cast<std::size_t>(count));
}

void setQuietLogging() {
  drogon::app().setLogLevel(trantor::Logger::kWarn);
}

std::shared_ptr<media_library::RequestCancel>
requestCancel(const RequestPtr &req) {
  if (!req || !req->attributes()) {
    return nullptr;
  }
  return req->attributes()
      ->get<std::shared_ptr<media_library::RequestCancel>>(kCancelAttribute);
}

std::shared_ptr<media_library::RequestCancel>
ensureRequestCancel(const RequestPtr &req,
                    std::optional<std::int64_t> deadline_ms) {
  if (!req || !req->attributes()) {
    return nullptr;
  }
  auto existing = requestCancel(req);
  if (existing != nullptr) {
    return existing;
  }
  auto created =
      std::make_shared<media_library::RequestCancel>(deadline_ms);
  req->attributes()->insert(kCancelAttribute, created);
  return created;
}

void startRequestPool(int workers, int queue, int request_timeout_ms) {
  musicd::TaskPoolOptions options;
  options.workers = workers > 0 ? static_cast<std::size_t>(workers) : 1;
  options.queue_capacity = queue > 0 ? static_cast<std::size_t>(queue) : 1;
  if (request_timeout_ms > 0) {
    options.default_work_timeout =
        std::chrono::milliseconds(request_timeout_ms);
  }
  auto fresh = musicd::make_task_pool(options);
  std::shared_ptr<musicd::ITaskPool> old;
  {
    std::lock_guard<std::mutex> lock(g_pool_mutex);
    old = std::move(g_request_pool);
    g_request_pool = std::move(fresh);
  }
  if (old) {
    old->stop();
  }
}

void stopRequestPool() {
  std::shared_ptr<musicd::ITaskPool> old;
  {
    std::lock_guard<std::mutex> lock(g_pool_mutex);
    old = std::move(g_request_pool);
  }
  if (old) {
    old->stop();
  }
}

namespace detail {

void run_blocking(const RequestPtr &req,
                  std::function<void(const ResponsePtr &)> &&callback,
                  std::function<ResponsePtr()> &&task) {
  auto state = std::make_shared<BlockingState>();
  state->callback = std::move(callback);
  if (req) {
    state->connection = req->getConnectionPtr();
  }

  // 提交时只建令牌，不带 deadline：执行预算必须从 worker 真正取到任务时
  // 起算，排队不消耗预算。预算由任务池在出队执行时 arm。
  state->cancel = std::make_shared<media_library::RequestCancel>();
  if (req && req->attributes()) {
    // 业务 handler 通过 context_of(req) 取同一个令牌。
    req->attributes()->insert(kCancelAttribute, state->cancel);
  }

  arm_disconnect_timer(state);

  std::shared_ptr<musicd::ITaskPool> pool;
  {
    std::lock_guard<std::mutex> lock(g_pool_mutex);
    pool = g_request_pool;
  }
  if (!pool) {
    finish_blocking(state, busy_response());
    return;
  }

  auto job = [state, task = std::move(task)](
                 media_library::RequestCancel &) mutable {
    // 池出队时已检查过令牌；这里再查一次，覆盖提交后、执行前才断连的窗口。
    if (state->cancel->should_stop()) {
      finish_blocking(state, stop_response(state->cancel->reason()));
      return;
    }
    ResponsePtr response;
    try {
      response = task();
    } catch (const std::exception &) {
      response = internal_response();
    } catch (...) {
      response = internal_response();
    }
    finish_blocking(state, std::move(response));
  };

  musicd::WorkOptions work;
  work.cancel = state->cancel;
  if (pool->submit(std::move(job), work) != musicd::SubmitOutcome::Accepted) {
    // 队列满或池已停止：提交者不等待，直接让 HTTP 层回 503 + Retry-After。
    finish_blocking(state, busy_response());
  }
}

} // namespace detail

} // namespace http_server