#include "providers/netease/api/transport.h"

#include "net/http_client.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace api_enhanced {
namespace {

std::int64_t now_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(system_clock::now().time_since_epoch())
      .count();
}

// 与 RequestCancel 的 deadline 同一时基。
std::int64_t monotonic_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// query 值一律百分号编码：cookie 里含 '='、';'、'+'，不编码会被后端截断。
std::string build_query(
    const std::vector<std::pair<std::string, std::string>> &query) {
  std::string out;
  for (const auto &item : query) {
    if (!out.empty()) {
      out.push_back('&');
    }
    out.append(http_client::encodePathSegment(item.first));
    out.push_back('=');
    out.append(http_client::encodePathSegment(item.second));
  }
  if (!out.empty()) {
    out.push_back('&');
  }
  // api-enhanced 对同 URL 有 2 分钟缓存，时间戳强制走真实请求。
  out.append("timestamp=");
  out.append(std::to_string(now_ms()));
  return out;
}

// HTTP 状态码 -> 领域错误码。限制是限制、故障是故障：
// 这里只出现故障类，限制类由上层根据 JSON 里的 code/fee 判定。
media_library::Error http_error(int status, const std::string &path) {
  if (status == 0) {
    media_library::Error error = media_library::Error::make(
        media_library::ErrorCode::ProviderUnavailable, "api-enhanced 连接失败");
    error.retryable = true;
    return error;
  }
  if (status == 408 || status == 504) {
    media_library::Error error = media_library::Error::make(
        media_library::ErrorCode::Timeout, "api-enhanced 请求超时");
    error.retryable = true;
    return error;
  }
  if (status == 429) {
    media_library::Error error = media_library::Error::make(
        media_library::ErrorCode::RateLimited, "api-enhanced 限流");
    error.retryable = true;
    return error;
  }
  // 上游 404 是「这个对象不存在」，不是「后端坏了」。api-enhanced 对缺失的
  // 歌单/专辑直接回 HTTP 404（曲目则回 200 + 空数组），不在这里区分的话
  // 库层的 NotFound 分支永远到不了，主 API 会把「没有」报成 503。
  if (status == 404) {
    return media_library::Error::make(
        media_library::ErrorCode::NotFound,
        "api-enhanced 返回 HTTP 404 (" + path + ")");
  }
  media_library::Error error = media_library::Error::make(
      media_library::ErrorCode::ProviderUnavailable,
      "api-enhanced 返回 HTTP " + std::to_string(status) + " (" + path + ")");
  error.retryable = status >= 500;
  return error;
}

class HttpNeteaseTransport final : public NeteaseTransport {
public:
  HttpNeteaseTransport(std::shared_ptr<http_client::HttpTransport> client,
                       std::string path_prefix, int timeout_ms)
      : client_(std::move(client)), path_prefix_(std::move(path_prefix)),
        timeout_ms_(timeout_ms) {}

  media_library::Result<NeteaseResponse> get(
      const std::string &path,
      const std::vector<std::pair<std::string, std::string>> &query,
      const media_library::CallContext &ctx) override {
    if (ctx.stopped()) {
      return media_library::Result<NeteaseResponse>::failure(ctx.stop_error());
    }

    std::int64_t timeout_ms = timeout_ms_ > 0 ? timeout_ms_ : 0;
    if (const std::optional<std::int64_t> deadline = ctx.deadline_ms();
        deadline.has_value()) {
      const std::int64_t left = *deadline - monotonic_ms();
      if (left <= 0) {
        ctx.stopped();
        return media_library::Result<NeteaseResponse>::failure(ctx.stop_error());
      }
      // 单次上游超时与整请求预算取较早者：不能拿 30s 去赌只剩 2s 的预算。
      if (timeout_ms <= 0 || left < timeout_ms) {
        timeout_ms = left;
      }
    }

    std::string target = path_prefix_;
    target.append(path);
    target.push_back('?');
    target.append(build_query(query));

    const http_client::CancelHook cancelled = [&ctx] { return ctx.stopped(); };
    const http_client::Response response =
        client_->request("GET", target, {}, std::string(), cancelled, timeout_ms);
    if (response.status == 0 && ctx.stopped()) {
      return media_library::Result<NeteaseResponse>::failure(ctx.stop_error());
    }
    if (response.status != 200) {
      return media_library::Result<NeteaseResponse>::failure(
          http_error(response.status, path));
    }
    return media_library::Result<NeteaseResponse>::success(
        NeteaseResponse{response.body, response.set_cookie});
  }

private:
  std::shared_ptr<http_client::HttpTransport> client_;
  std::string path_prefix_;
  int timeout_ms_;
};

// 节流装饰器：一个实例只服务一个库。
// 时间基准用 steady_clock——间隔是「等了多久」，不受系统时间调整影响。
class ThrottledTransport final : public NeteaseTransport {
public:
  ThrottledTransport(std::shared_ptr<NeteaseTransport> inner,
                     int max_concurrency, int min_interval_ms)
      : inner_(std::move(inner)),
        max_concurrency_(max_concurrency > 0 ? max_concurrency : 0),
        min_interval_ms_(min_interval_ms > 0 ? min_interval_ms : 0) {}

  media_library::Result<NeteaseResponse> get(
      const std::string &path,
      const std::vector<std::pair<std::string, std::string>> &query,
      const media_library::CallContext &ctx) override {
    if (!inner_) {
      return media_library::Result<NeteaseResponse>::failure(
          media_library::Error::make(
              media_library::ErrorCode::ProviderUnavailable,
              "netease transport is not configured"));
    }

    // 两道闸门都按「真实请求」计数，所以必须在 inner_->get() 之外持锁。
    // 先等名额再等间隔：占着名额干等间隔会无谓压低并行度。
    if (!acquire_slot(ctx)) {
      return media_library::Result<NeteaseResponse>::failure(ctx.stop_error());
    }
    media_library::Result<NeteaseResponse> result =
        inner_->get(path, query, ctx);
    release_slot();
    return result;
  }

private:
  // 拿名额 + 等到允许发起的时刻；成功时时间线已推到下一次。
  // 返回 false 表示 ctx 已停止，原因由调用方通过 ctx.stop_error() 取。
  bool acquire_slot(const media_library::CallContext &ctx) {
    std::unique_lock<std::mutex> lock(mutex_);

    // 令牌没有回调，只能小步醒来检查；50ms 足够及时释放 worker。
    constexpr std::int64_t kPollMs = 50;

    while (max_concurrency_ > 0 && in_flight_ >= max_concurrency_) {
      if (ctx.stopped()) {
        return false;
      }
      cv_.wait_for(lock, std::chrono::milliseconds(kPollMs));
    }
    if (ctx.stopped()) {
      return false;
    }

    while (min_interval_ms_ > 0 && monotonic_ms() < next_allowed_ms_) {
      if (ctx.stopped()) {
        return false;
      }
      const std::int64_t left = next_allowed_ms_ - monotonic_ms();
      cv_.wait_for(lock,
                   std::chrono::milliseconds(std::min(left, kPollMs)));
    }
    if (ctx.stopped()) {
      return false;
    }
    if (min_interval_ms_ > 0) {
      // 现在允许发起：把时间线推到「本次发起时刻 + 间隔」。
      next_allowed_ms_ = monotonic_ms() + min_interval_ms_;
    }

    ++in_flight_;
    return true;
  }

  void release_slot() {
    std::unique_lock<std::mutex> lock(mutex_);
    if (in_flight_ > 0) {
      --in_flight_;
    }
    // 名额可能刚空出来；间隔也可能已到点。两种情况都值得唤醒。
    cv_.notify_all();
  }

  std::shared_ptr<NeteaseTransport> inner_;
  int max_concurrency_ = 0;
  int min_interval_ms_ = 0;

  std::mutex mutex_;
  std::condition_variable cv_;
  int in_flight_ = 0;
  std::int64_t next_allowed_ms_ = 0;
};

} // namespace

std::shared_ptr<NeteaseTransport>
make_http_transport(const NeteaseTransportOptions &options,
                    std::shared_ptr<http_client::HttpTransport> transport) {
  // api_base 仍决定路径前缀；注入 transport 时它只用于拼 target，不再建连接。
  http_client::Url base;
  const bool parsed =
      !options.api_base.empty() && http_client::parseUrl(options.api_base, base);
  if (!parsed && transport == nullptr) {
    return nullptr;
  }
  // api_base 允许带路径前缀（反代到 /netease 之类）；根路径视为空前缀。
  std::string prefix;
  if (parsed) {
    prefix = base.path;
    if (prefix == "/") {
      prefix.clear();
    }
    while (!prefix.empty() && prefix.back() == '/') {
      prefix.pop_back();
    }
  }
  if (transport == nullptr) {
    transport = std::make_shared<http_client::Client>(std::move(base));
  }
  return std::make_shared<HttpNeteaseTransport>(std::move(transport),
                                                std::move(prefix),
                                                options.timeout_ms);
}

std::shared_ptr<NeteaseTransport>
make_throttled_transport(std::shared_ptr<NeteaseTransport> inner,
                         int max_concurrency, int min_interval_ms) {
  if (inner == nullptr) {
    return nullptr;
  }
  // 两道闸门都不限时直接返回原对象：少一层虚调用，也便于排查。
  if (max_concurrency <= 0 && min_interval_ms <= 0) {
    return inner;
  }
  return std::make_shared<ThrottledTransport>(std::move(inner),
                                              max_concurrency,
                                              min_interval_ms);
}

} // namespace api_enhanced
