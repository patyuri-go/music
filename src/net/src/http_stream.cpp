#include "net/http_stream.h"

#include "core/error.h"
#include "net/http_client.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <functional>
#include <mutex>
#include <utility>

namespace musicd::io {
namespace {

constexpr std::size_t kReadChunk = 65536;

Error internal_error(std::string message) {
  return Error::make(ErrorCode::Internal, std::move(message));
}

// 把打开阶段的 Error 收敛成字节层错误。打开失败只可能是这几类；
// 其余按 Io 处理。
ByteIoError byte_error_from(const Error &error) {
  switch (error.code) {
  case ErrorCode::Cancelled:
    return ByteIoError::Aborted;
  case ErrorCode::Timeout:
  case ErrorCode::ProviderUnavailable:
    return ByteIoError::Disconnected;
  case ErrorCode::InvalidRequest:
    return ByteIoError::InvalidArgument;
  default:
    return ByteIoError::Io;
  }
}

// 只接受绝对 http(s) 地址：相对 Location 需要按响应 URL 解析，这里不做，
// 直接退回「跟随跳转」的旧路径，行为不会比改动前差。
bool is_absolute_http(const std::string &location) {
  return location.rfind("http://", 0) == 0 ||
         location.rfind("https://", 0) == 0;
}

// 启动时注入的上游水位；0 表示交给 http_client 用默认值。
std::atomic<std::size_t> g_upstream_buffer_bytes{0};

// ---------------------------------------------------------------------------
// 远端（WebDAV / HTTP）流
//
// http_client::Stream 是顺序句柄，seek 只能靠带 Range 重新开一次连接，
// 因此这里维护「当前连接对应的起始偏移」，seek 先关后置。
// ---------------------------------------------------------------------------

class HttpByteStream final : public IByteReader,
                             public IStreamMetadata,
                             public ISeekableReader,
                             public ILocalPath {
public:
  static Result<std::unique_ptr<IByteReader>>
  open(std::string locator, std::string mime_type,
       std::optional<std::int64_t> size, bool seekable,
       std::int64_t open_timeout_ms, int max_redirects,
       std::size_t buffer_bytes, http_client::CancelHook abandon) {
    if (locator.empty()) {
      return Result<std::unique_ptr<IByteReader>>::failure(
          internal_error("byte stream has no locator"));
    }
    StreamInfo info;
    info.mime_type = std::move(mime_type);
    info.size_bytes = size.value_or(-1);
    info.seekable = seekable;
    std::unique_ptr<IByteReader> stream(new HttpByteStream(
        std::move(locator), std::move(info), open_timeout_ms, max_redirects,
        buffer_bytes, std::move(abandon)));
    return Result<std::unique_ptr<IByteReader>>::success(std::move(stream));
  }

  ~HttpByteStream() override { close_handle(); }

  StreamInfo info() const override { return info_; }

  // 打开连接并从响应头补齐长度/mime；失败时把错误留给调用方。
  //
  // 探针只验证定位器本身：存储节点用 3xx 交出直链时，只把地址记下来，
  // 不跟过去连云。否则每次 seek 都会：探针连一次云（丢弃）→ 带 Range
  // 再连一次云，白付一份上游成本。
  Status prepare() override {
    if (open_) {
      return Status::success();
    }
    if (!resolved_locator_.empty()) {
      // 直链已在探针阶段拿到，真正读取时再连。
      return Status::success();
    }
    if (!open_at(/*probing=*/true)) {
      return Status::failure(open_error_);
    }
    return Status::success();
  }

  Result<std::size_t, ByteIoError> read(ByteSpan buffer) override {
    if (buffer.empty()) {
      return Result<std::size_t, ByteIoError>::success(0);
    }
    if (!ensure_open()) {
      return Result<std::size_t, ByteIoError>::failure(
          byte_error_from(open_error_));
    }
    if (abandoned()) {
      close_handle();
      return Result<std::size_t, ByteIoError>::failure(ByteIoError::Aborted);
    }
    std::size_t want = std::min<std::size_t>(buffer.size(), kReadChunk);
    if (info_.size_bytes >= 0) {
      const std::int64_t remaining = info_.size_bytes - offset_;
      if (remaining <= 0) {
        close_handle();
        return Result<std::size_t, ByteIoError>::success(0);
      }
      if (static_cast<std::int64_t>(want) > remaining) {
        want = static_cast<std::size_t>(remaining);
      }
    }
    const long long got =
        handle_.read(reinterpret_cast<char *>(buffer.data()), want);
    if (got == 0) {
      // 正常 EOF：上游读完了。
      close_handle();
      return Result<std::size_t, ByteIoError>::success(0);
    }
    if (got < 0) {
      // 传输错误或已取消。绝不能当成 EOF —— 否则客户端会把截断的音频
      // 当作完整文件静默接受。
      const bool was_cancelled = abandoned();
      close_handle();
      if (was_cancelled) {
        return Result<std::size_t, ByteIoError>::failure(
            ByteIoError::Aborted);
      }
      return Result<std::size_t, ByteIoError>::failure(
          ByteIoError::Disconnected);
    }
    offset_ += got;
    return Result<std::size_t, ByteIoError>::success(
        static_cast<std::size_t>(got));
  }

  Result<void, ByteIoError> seek(std::int64_t offset) override {
    if (offset < 0) {
      return Result<void, ByteIoError>::failure(ByteIoError::InvalidArgument);
    }
    if (!info_.seekable) {
      return Result<void, ByteIoError>::failure(ByteIoError::InvalidArgument);
    }
    // 允许 seek 越过末尾：随后的 read 会立即返回 EOF。
    close_handle();
    offset_ = offset;
    return Result<void, ByteIoError>::success();
  }

  std::optional<std::string> local_path() const override { return std::nullopt; }

  void abort() noexcept override {
    // 幂等 + 可从任意线程调用。这里只碰「取消闭包」和标志，不碰 open_ /
    // handle_：它们归读线程所有，跨线程修改会造成数据竞争。
    std::function<void()> fn;
    {
      std::lock_guard<std::mutex> lock(cancel_mutex_);
      cancelled_ = true;
      fn = cancel_fn_;
    }
    if (fn) {
      fn(); // SharedStream::cancel() 本身线程安全，会唤醒阻塞的 read
    }
  }

private:
  HttpByteStream(std::string locator, StreamInfo info,
                 std::int64_t open_timeout_ms, int max_redirects,
                 std::size_t buffer_bytes, http_client::CancelHook abandon)
      : locator_(std::move(locator)), info_(std::move(info)),
        open_timeout_ms_(open_timeout_ms), max_redirects_(max_redirects),
        buffer_bytes_(buffer_bytes), abandon_(std::move(abandon)) {}

  // 取消标志或调用方给的放弃判据任一为真。
  bool abandoned() const {
    if (cancelled_.load()) {
      return true;
    }
    return abandon_ && abandon_();
  }

  // 显式传入优先；否则用启动时注入的全局值；两者都没有就交给
  // http_client 的默认水位。
  std::size_t effective_buffer_bytes() const {
    if (buffer_bytes_ > 0) {
      return buffer_bytes_;
    }
    return g_upstream_buffer_bytes.load();
  }

  bool ensure_open() { return open_at(/*probing=*/false); }

  // probing=true 时用于 prepare()：不跟随 3xx，把存储节点交出的直链记进
  // resolved_locator_。probing=false 时是真正要读字节的连接，允许跟随
  // 重定向（直链本身可能还会再跳一次）。
  bool open_at(bool probing) {
    if (open_) {
      return true;
    }
    if (abandoned()) {
      open_error_ = Error::make(ErrorCode::Cancelled, "remote stream cancelled");
      return false;
    }
    const std::string &target =
        resolved_locator_.empty() ? locator_ : resolved_locator_;
    http_client::Url base;
    if (!http_client::parseUrl(target, base)) {
      open_error_ = Error::make(ErrorCode::ProviderUnavailable,
                               "cannot parse remote locator");
      return false;
    }
    std::vector<std::string> extra;
    if (info_.seekable) {
      extra.push_back("Range: bytes=" + std::to_string(offset_) + "-");
    }
    http_client::Stream stream = http_client::openStream(
        base, base.path, extra, open_timeout_ms_,
        probing ? 0 : max_redirects_, effective_buffer_bytes(),
        abandon_ ? http_client::CancelHook(abandon_) : http_client::CancelHook{});
    if (probing && stream.status >= 300 && stream.status < 400) {
      // 存储节点把上游直链以 3xx 交出来：只记地址，不跟过去连云。
      std::string location;
      if (const auto it = stream.headers.find("location");
          it != stream.headers.end()) {
        location = it->second;
      }
      if (stream.close) {
        stream.close();
      }
      if (is_absolute_http(location)) {
        resolved_locator_ = std::move(location);
        return true;
      }
      // 拿不到可用的绝对直链（相对路径/非 http）：退回旧的「跟随跳转」
      // 探针，宁可多付一次上游，也不要后面读不到字节。
      return open_at(/*probing=*/false);
    }
    if (stream.status != 200 && stream.status != 206) {
      if (stream.close) {
        stream.close();
      }
      if (stream.timed_out) {
        open_error_ = Error::make(ErrorCode::Timeout,
                                 "remote stream timed out");
      } else {
        open_error_ = Error::make(ErrorCode::ProviderUnavailable,
                                 "cannot open remote stream");
        open_error_.retryable = stream.status == 0;
      }
      return false;
    }
    if (info_.size_bytes < 0) {
      if (stream.length >= 0) {
        info_.size_bytes = stream.length + (stream.status == 206 ? offset_ : 0);
      } else if (const auto it = stream.headers.find("content-range");
                 it != stream.headers.end()) {
        const std::size_t slash = it->second.find('/');
        if (slash != std::string::npos) {
          try {
            info_.size_bytes = std::stoll(it->second.substr(slash + 1));
          } catch (const std::exception &) {
            info_.size_bytes = -1;
          }
        }
      }
    }
    if (info_.mime_type.empty()) {
      const auto it = stream.headers.find("content-type");
      if (it != stream.headers.end()) {
        info_.mime_type = it->second;
      }
    }
    if (!info_.etag.has_value()) {
      // 上游 ETag 优先；缺失时回退 Content-MD5，再回退 Last-Modified。
      // 前缀用于区分来源，避免不同类型的校验值被拿来做相等比较。
      const auto etag = stream.headers.find("etag");
      const auto md5 = stream.headers.find("content-md5");
      const auto modified = stream.headers.find("last-modified");
      if (etag != stream.headers.end() && !etag->second.empty()) {
        info_.etag = "etag:" + etag->second;
      } else if (md5 != stream.headers.end() && !md5->second.empty()) {
        info_.etag = "md5:" + md5->second;
      } else if (modified != stream.headers.end() &&
                 !modified->second.empty()) {
        info_.etag = "lm:" + modified->second;
      }
    }
    handle_ = std::move(stream);
    {
      // 抓一份取消闭包，供 abort() 从别的线程安全调用。
      std::lock_guard<std::mutex> lock(cancel_mutex_);
      cancel_fn_ = handle_.close;
    }
    open_ = true;
    return true;
  }

  void close_handle() {
    if (open_) {
      std::function<void()> fn;
      {
        std::lock_guard<std::mutex> lock(cancel_mutex_);
        fn = handle_.close;
        cancel_fn_ = nullptr;
      }
      if (fn) {
        fn();
      }
      open_ = false;
    }
  }

  std::string locator_;
  // 探针阶段从 3xx 响应里拿到的绝对直链；非空时读取直接连它，跳过存储
  // 节点。签名地址通常几十分钟内有效，同一条流内的多次 seek 都能复用。
  std::string resolved_locator_;
  StreamInfo info_;
  std::int64_t offset_ = 0;
  std::int64_t open_timeout_ms_ = 0;
  // > 0 时跟随 3xx：存储节点可以把直链以 302 交出来。
  int max_redirects_ = 0;
  // 0 表示沿用启动时注入的全局水位。
  std::size_t buffer_bytes_ = 0;
  http_client::Stream handle_;
  bool open_ = false;
  Error open_error_;
  // abort() 可跨线程调用，所以取消闭包与标志各自有锁；open_ / handle_
  // 仍只归读线程所有，避免竞争。
  mutable std::mutex cancel_mutex_;
  std::function<void()> cancel_fn_;
  std::atomic<bool> cancelled_{false};
  // 调用方给的放弃判据（断连/预算）；可空。
  http_client::CancelHook abandon_;
};
} // namespace

Result<std::unique_ptr<IByteReader>>
make_http_stream(std::string locator, std::string mime_type,
                 std::optional<std::int64_t> size, bool seekable,
                 std::int64_t open_timeout_ms, int max_redirects,
                 std::size_t buffer_bytes, http_client::CancelHook abandon) {
  return HttpByteStream::open(std::move(locator), std::move(mime_type), size,
                              seekable, open_timeout_ms, max_redirects,
                              buffer_bytes, std::move(abandon));
}

void set_upstream_buffer_bytes(std::size_t bytes) {
  g_upstream_buffer_bytes.store(bytes);
}

} // namespace musicd::io