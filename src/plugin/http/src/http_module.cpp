#include "plugin/http/http_module.h"

#include "net/cookie_jar.h"
#include "net/http_client.h"
#include "plugin/byte_io.h"
#include "plugin/http/pending_request.h"
#include "url_resolve.h"
#include "worker_pool.h"

#include <sol/sol.hpp>
#include <sol/utility/is_integer.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <exception>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace musicd::plugin {
namespace {

constexpr const char *kPendingMeta = "musicd.http.pending";
constexpr int kMaxRedirects = 5;

std::string lower_ascii(std::string text) {
  for (char &c : text) {
    const unsigned char u = static_cast<unsigned char>(c);
    if (u >= 'A' && u <= 'Z') {
      c = static_cast<char>(u - 'A' + 'a');
    }
  }
  return text;
}

bool valid_token(const std::string &text) {
  if (text.empty()) {
    return false;
  }
  for (const unsigned char c : text) {
    const bool alpha = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    const bool digit = c >= '0' && c <= '9';
    const bool symbol = c == '!' || c == '#' || c == '$' || c == '%' ||
                        c == '&' || c == '\'' || c == '*' || c == '+' ||
                        c == '-' || c == '.' || c == '^' || c == '_' ||
                        c == '`' || c == '|' || c == '~';
    if (!alpha && !digit && !symbol) {
      return false;
    }
  }
  return true;
}

bool has_disallowed_url_char(const std::string &url) {
  for (const unsigned char c : url) {
    if (c <= 0x20 || c == 0x7F) {
      return true;
    }
  }
  return false;
}

bool contains_crlf(const std::string &text) {
  return text.find('\r') != std::string::npos ||
         text.find('\n') != std::string::npos;
}

std::string_view trim_ascii(std::string_view text);

bool has_header(const std::vector<std::string> &headers,
                const std::string &name) {
  const std::string wanted = lower_ascii(name);
  for (const std::string &line : headers) {
    const std::size_t colon = line.find(':');
    if (colon == std::string::npos) {
      continue;
    }
    const std::string name(trim_ascii(line.substr(0, colon)));
    if (lower_ascii(name) == wanted) {
      return true;
    }
  }
  return false;
}

// 每跳开始从 jar 取当前 Cookie 快照，附加到请求头；显式 Cookie 头优先。
std::vector<std::string>
build_hop_headers(const std::vector<std::string> &base_headers,
                  const std::shared_ptr<http_client::CookieJar> &jar,
                  const std::string &url) {
  std::vector<std::string> headers = base_headers;
  if (!jar || has_header(headers, "cookie")) {
    return headers;
  }
  std::string cookie;
  std::string error;
  if (jar->cookie_header(url, cookie, error) && !cookie.empty()) {
    headers.push_back("Cookie: " + cookie);
  }
  return headers;
}

std::int64_t steady_now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// host.http.request 的失败返回值：nil, {code, message, retryable}。
// raw lua_CFunction 只取栈顶 2 个值作为返回值，因此不必清空栈。
int reject(lua_State *L, const char *code, const std::string &message,
           bool retryable = false) {
  sol::state_view view(L);
  sol::table error = view.create_table(0, 3);
  error["code"] = std::string(code);
  error["message"] = message;
  error["retryable"] = retryable;
  sol::stack::push(L, sol::lua_nil);
  sol::stack::push(L, error);
  return 2;
}

using PendingPtr = std::shared_ptr<PendingRequest>;

// 按 metatable 名取回请求句柄；sol2 没有等价的 testudata 封装。
PendingPtr *pending_at(lua_State *L, int index) {
  void *memory = luaL_testudata(L, index, kPendingMeta);
  if (memory == nullptr) {
    return nullptr;
  }
  return static_cast<PendingPtr *>(memory);
}

int push_handle(lua_State *L, PendingPtr pending) {
  // 句柄是 full userdata，内部用 placement new 放 shared_ptr；
  // __gc 元方法负责析构，保持与 sol::usertype 无关的稳定地址。
  void *memory = lua_newuserdatauv(L, sizeof(PendingPtr), 0);
  new (memory) PendingPtr(std::move(pending));
  sol::state_view view(L);
  sol::object metatable = view.registry()[kPendingMeta];
  sol::stack::push(L, metatable);
  lua_setmetatable(L, -2);
  return 1;
}

// 会 yield 的函数保持 raw lua_CFunction：Lua 5.5 在 yield 后直接把恢复值
// 当作该 C 函数的返回值，不能经过 sol2 的 lambda trampoline。
int lua_pending_await(lua_State *L) {
  PendingPtr *slot = pending_at(L, 1);
  if (slot == nullptr || !*slot) {
    return reject(L, "internal", "无效的请求句柄");
  }
  PendingRequest *pending = slot->get();
  if (!pending->mark_awaiting()) {
    return reject(L, "invalid_request", "该请求已在等待中");
  }
  int count = 0;
  if (PluginExecutor *executor = pending->executor().get()) {
    count = executor->await(*slot);
  }
  if (count == 0 && pending->ready()) {
    count = pending->push_results(sol::state_view(L));
  }
  pending->clear_awaiting();
  if (count == 0) {
    return reject(L, "internal", "无法等待请求");
  }
  return count;
}

// 只读写 userdata 句柄；由 metatable 直接注册为 raw 方法。
int lua_pending_cancel(lua_State *L) {
  PendingPtr *slot = pending_at(L, 1);
  if (slot != nullptr && *slot) {
    (*slot)->cancel();
  }
  return 0;
}

// __gc 元方法：Lua 5.5 在回收时直接调用，保留 raw 实现以精确控制
// shared_ptr 的析构与请求取消顺序。
int lua_pending_gc(lua_State *L) {
  PendingPtr *slot = pending_at(L, 1);
  if (slot != nullptr) {
    if (*slot) {
      (*slot)->cancel();
    }
    std::destroy_at(slot);
  }
  return 0;
}

void ensure_pending_metatable(sol::state_view view) {
  sol::table registry = view.registry();
  const sol::object existing = registry.get<sol::object>(kPendingMeta);
  if (existing.get_type() == sol::type::table) {
    return;
  }
  sol::table metatable = view.create_table();
  metatable["await"] = &lua_pending_await;
  metatable["cancel"] = &lua_pending_cancel;
  metatable["__index"] = metatable;
  metatable["__gc"] = &lua_pending_gc;
  metatable["__metatable"] = std::string(kPendingMeta);
  registry[kPendingMeta] = metatable;
}

bool is_redirect_status(long status) {
  return status == 301 || status == 302 || status == 303 || status == 307 ||
         status == 308;
}

PendingRequest::Response make_response(const http_client::Response &response,
                                       const std::string &final_url) {
  PendingRequest::Response out;
  out.status = response.status;
  out.body = response.body;
  out.final_url = final_url;
  for (const auto &entry : response.headers) {
    out.headers[lower_ascii(entry.first)] = entry.second;
  }
  return out;
}

std::string_view trim_ascii(std::string_view text) {
  while (!text.empty() &&
         (text.front() == ' ' || text.front() == '\t' ||
          text.front() == '\r' || text.front() == '\n')) {
    text.remove_prefix(1);
  }
  while (!text.empty() &&
         (text.back() == ' ' || text.back() == '\t' ||
          text.back() == '\r' || text.back() == '\n')) {
    text.remove_suffix(1);
  }
  return text;
}

std::optional<std::int64_t> parse_nonnegative_size(std::string_view text) {
  text = trim_ascii(text);
  if (text.empty()) {
    return std::nullopt;
  }
  std::uint64_t value = 0;
  const auto result =
      std::from_chars(text.data(), text.data() + text.size(), value);
  if (result.ec != std::errc() || result.ptr != text.data() + text.size() ||
      value > static_cast<std::uint64_t>(
                  std::numeric_limits<std::int64_t>::max())) {
    return std::nullopt;
  }
  return static_cast<std::int64_t>(value);
}

std::optional<std::int64_t>
parse_content_range_total(const std::string &value) {
  const auto slash = value.rfind('/');
  if (slash == std::string::npos || slash + 1 >= value.size()) {
    return std::nullopt;
  }
  std::string_view total(value.data() + slash + 1, value.size() - slash - 1);
  total = trim_ascii(total);
  if (total.empty() || total == "*") {
    return std::nullopt;
  }
  return parse_nonnegative_size(total);
}

struct ParsedContentRange {
  bool has_range = false;
  std::int64_t start = 0;
  std::int64_t end = 0;
  std::optional<std::int64_t> total;
};

// 解析 `bytes <start>-<end>/<total>` 与 416 的 `bytes */<total>`。
// 单位只接受 bytes；total 允许 `*`。
std::optional<ParsedContentRange>
parse_content_range(const std::string &value) {
  std::string_view text = trim_ascii(value);
  const std::size_t unit_end = text.find_first_of(" \t");
  if (unit_end == std::string_view::npos || unit_end == 0) {
    return std::nullopt;
  }
  if (lower_ascii(std::string(text.substr(0, unit_end))) != "bytes") {
    return std::nullopt;
  }
  text = trim_ascii(text.substr(unit_end + 1));
  const std::size_t slash = text.find('/');
  if (slash == std::string_view::npos || slash == 0) {
    return std::nullopt;
  }
  const std::string_view range_spec = trim_ascii(text.substr(0, slash));
  const std::string_view total_spec = trim_ascii(text.substr(slash + 1));
  if (range_spec.empty() || total_spec.empty()) {
    return std::nullopt;
  }

  ParsedContentRange out;
  if (total_spec != "*") {
    const auto total = parse_nonnegative_size(total_spec);
    if (!total.has_value()) {
      return std::nullopt;
    }
    out.total = *total;
  }
  if (range_spec == "*") {
    return out;
  }
  const std::size_t dash = range_spec.find('-');
  if (dash == std::string_view::npos || dash == 0 ||
      dash + 1 >= range_spec.size()) {
    return std::nullopt;
  }
  const auto start = parse_nonnegative_size(range_spec.substr(0, dash));
  const auto end = parse_nonnegative_size(range_spec.substr(dash + 1));
  if (!start.has_value() || !end.has_value() || *end < *start) {
    return std::nullopt;
  }
  if (out.total.has_value() && *out.total <= *end) {
    return std::nullopt;
  }
  out.has_range = true;
  out.start = *start;
  out.end = *end;
  return out;
}

bool header_has_token(std::string_view value, const char *token) {
  std::size_t start = 0;
  while (start <= value.size()) {
    const std::size_t comma = value.find(',', start);
    const std::string_view part =
        trim_ascii(value.substr(start, comma == std::string_view::npos
                                           ? std::string_view::npos
                                           : comma - start));
    if (lower_ascii(std::string(part)) == token) {
      return true;
    }
    if (comma == std::string_view::npos) {
      break;
    }
    start = comma + 1;
  }
  return false;
}

bool accepts_byte_ranges(
    long status, const std::map<std::string, std::string> &headers) {
  if (status == 206) {
    return true;
  }
  const auto it = headers.find("accept-ranges");
  if (it == headers.end()) {
    return false;
  }
  return header_has_token(it->second, "bytes");
}

std::vector<std::string>
headers_with_range(const std::vector<std::string> &headers,
                   std::int64_t offset) {
  std::vector<std::string> out;
  out.reserve(headers.size() + 1);
  for (const std::string &line : headers) {
    const std::size_t colon = line.find(':');
    if (colon != std::string::npos) {
      const std::string_view name =
          trim_ascii(std::string_view(line).substr(0, colon));
      if (lower_ascii(std::string(name)) == "range") {
        continue;
      }
    }
    out.push_back(line);
  }
  out.push_back("Range: bytes=" + std::to_string(offset) + "-");
  return out;
}

std::int64_t initial_stream_offset(
    long status, const std::map<std::string, std::string> &headers) {
  if (status != 206) {
    return 0;
  }
  const auto it = headers.find("content-range");
  if (it == headers.end()) {
    return 0;
  }
  const auto parsed = parse_content_range(it->second);
  if (!parsed.has_value() || !parsed->has_range) {
    return 0;
  }
  return parsed->start;
}

std::map<std::string, std::string>
normalize_headers(const std::map<std::string, std::string> &headers) {
  std::map<std::string, std::string> out;
  for (const auto &entry : headers) {
    out[lower_ascii(entry.first)] = entry.second;
  }
  return out;
}

io::StreamInfo build_stream_info(
    long status, const std::map<std::string, std::string> &headers) {
  io::StreamInfo info;
  info.mime_type.clear();
  info.size_bytes = -1;
  info.seekable = accepts_byte_ranges(status, headers);
  info.etag.reset();

  const auto get = [&headers](const char *key) -> const std::string * {
    const auto it = headers.find(key);
    return it == headers.end() ? nullptr : &it->second;
  };
  if (const std::string *content_type = get("content-type")) {
    info.mime_type = *content_type;
  }

  bool size_set = false;
  if (status == 206) {
    if (const std::string *content_range = get("content-range")) {
      const auto total = parse_content_range_total(*content_range);
      if (total.has_value()) {
        info.size_bytes = *total;
        size_set = true;
      } else {
        const auto parsed = parse_content_range(*content_range);
        if (parsed.has_value() && !parsed->total.has_value()) {
          // 206 的 Content-Length 只是本段长度，不能当作总长。
          size_set = true;
        }
      }
    }
  }
  if (!size_set) {
    if (const std::string *content_length = get("content-length")) {
      const auto length = parse_nonnegative_size(*content_length);
      if (length.has_value()) {
        info.size_bytes = *length;
      }
    }
  }

  if (const std::string *etag = get("etag");
      etag != nullptr && !etag->empty()) {
    info.etag = "etag:" + *etag;
  } else if (const std::string *content_md5 = get("content-md5");
             content_md5 != nullptr && !content_md5->empty()) {
    info.etag = "md5:" + *content_md5;
  } else if (const std::string *last_modified = get("last-modified");
             last_modified != nullptr && !last_modified->empty()) {
    info.etag = "lm:" + *last_modified;
  }
  return info;
}

sol::table make_stream_info_table(sol::state_view view,
                                  const io::StreamInfo &info) {
  sol::table table = view.create_table(0, 4);
  table["mime_type"] = info.mime_type;
  table["size_bytes"] = static_cast<lua_Integer>(info.size_bytes);
  table["seekable"] = info.seekable;
  if (info.etag.has_value()) {
    table["etag"] = *info.etag;
  } else {
    table["etag"] = sol::lua_nil;
  }
  return table;
}

struct OpenRequest {
  std::string url;
  std::vector<std::string> headers;
  std::int64_t timeout_ms = 10000;
  std::shared_ptr<http_client::CookieJar> cookie_jar;
};

struct OpenedStream {
  http_client::Stream stream;
  io::StreamInfo metadata;
  long status = 0;
  std::map<std::string, std::string> headers;
  std::string final_url;
};

struct OpenAttempt {
  bool ok = false;
  bool cancelled = false;
  OpenedStream opened;
  const char *error_code = nullptr;
  std::string error_message;
  bool error_retryable = false;
};

void close_http_stream(http_client::Stream &stream) noexcept {
  if (stream.close) {
    try {
      stream.close();
    } catch (...) {
    }
  }
}

OpenAttempt open_http_stream(const OpenRequest &request,
                             const std::function<bool()> &cancelled);

// 已打开的响应流读取者。线程约定与 IByteReader 一致：read 只在 stream pool
// 的工作线程串行调用；abort()/close 可从 runner 线程调用，通过 Stream.close
// 唤醒并终止阻塞读取，不参与 read 的互斥锁。
//
// 不直接实现 ISeekableReader：只有上游明确支持字节范围（206 或
// Accept-Ranges: bytes）时，才由 SeekableHttpByteReader 提供 seek 能力。
// seek 本身只记录偏移并关闭当前连接，下一次 read 再带 Range 重连。
class HttpByteReader : public io::IByteReader,
                       public io::IStreamMetadata {
public:
  HttpByteReader(OpenRequest request, OpenedStream opened)
      : request_(std::move(request)),
        info_(opened.metadata),
        final_url_(std::move(opened.final_url)),
        offset_(initial_stream_offset(opened.status, opened.headers)) {
    install_stream(std::move(opened.stream));
  }

  ~HttpByteReader() override { close_handle(); }

  Result<std::size_t, io::ByteIoError>
  read(io::ByteSpan buffer) override {
    if (aborted_.load(std::memory_order_acquire)) {
      return Result<std::size_t, io::ByteIoError>::failure(
          io::ByteIoError::Aborted);
    }
    if (failed_.load(std::memory_order_acquire)) {
      return Result<std::size_t, io::ByteIoError>::failure(
          io::ByteIoError::Disconnected);
    }
    if (buffer.size() == 0 || eof_.load(std::memory_order_acquire)) {
      return Result<std::size_t, io::ByteIoError>::success(0);
    }

    if (const std::int64_t known = known_size();
        known >= 0 && offset_ >= known) {
      eof_.store(true, std::memory_order_release);
      close_handle();
      return Result<std::size_t, io::ByteIoError>::success(0);
    }

    if (!read_) {
      ReconnectStatus status = ReconnectStatus::Failed;
      try {
        status = reconnect();
      } catch (...) {
        status = ReconnectStatus::Failed;
      }
      if (status == ReconnectStatus::Aborted) {
        close_handle();
        return Result<std::size_t, io::ByteIoError>::failure(
            io::ByteIoError::Aborted);
      }
      if (status == ReconnectStatus::Failed) {
        failed_.store(true, std::memory_order_release);
        close_handle();
        return Result<std::size_t, io::ByteIoError>::failure(
            io::ByteIoError::Disconnected);
      }
      if (eof_.load(std::memory_order_acquire)) {
        return Result<std::size_t, io::ByteIoError>::success(0);
      }
      if (!read_) {
        failed_.store(true, std::memory_order_release);
        close_handle();
        return Result<std::size_t, io::ByteIoError>::failure(
            io::ByteIoError::Disconnected);
      }
    }

    std::size_t want = buffer.size();
    if (const std::int64_t known = known_size(); known >= 0) {
      const std::int64_t remaining = known - offset_;
      if (remaining <= 0) {
        eof_.store(true, std::memory_order_release);
        close_handle();
        return Result<std::size_t, io::ByteIoError>::success(0);
      }
      if (static_cast<std::uint64_t>(want) >
          static_cast<std::uint64_t>(remaining)) {
        want = static_cast<std::size_t>(remaining);
      }
    }
    long long got = -1;
    try {
      got = read_(reinterpret_cast<char *>(buffer.data()), want);
    } catch (...) {
      got = -1;
    }
    if (got > 0) {
      offset_ += got;
      return Result<std::size_t, io::ByteIoError>::success(
          static_cast<std::size_t>(got));
    }
    if (got == 0) {
      eof_.store(true, std::memory_order_release);
      close_handle();
      return Result<std::size_t, io::ByteIoError>::success(0);
    }
    if (aborted_.load(std::memory_order_acquire)) {
      close_handle();
      return Result<std::size_t, io::ByteIoError>::failure(
          io::ByteIoError::Aborted);
    }
    failed_.store(true, std::memory_order_release);
    close_handle();
    return Result<std::size_t, io::ByteIoError>::failure(
        io::ByteIoError::Disconnected);
  }

  void abort() noexcept override {
    aborted_.store(true, std::memory_order_release);
    std::function<void()> fn;
    {
      std::lock_guard<std::mutex> lock(cancel_mutex_);
      fn = cancel_fn_;
    }
    if (fn) {
      try {
        fn();
      } catch (...) {
      }
    }
  }

  io::StreamInfo info() const override {
    std::lock_guard<std::mutex> lock(info_mutex_);
    return info_;
  }

  Status prepare() override { return Status::success(); }

protected:
  Result<void, io::ByteIoError> seek_offset(std::int64_t offset) {
    if (offset < 0) {
      return Result<void, io::ByteIoError>::failure(
          io::ByteIoError::InvalidArgument);
    }
    if (aborted_.load(std::memory_order_acquire)) {
      return Result<void, io::ByteIoError>::failure(io::ByteIoError::Aborted);
    }
    if (failed_.load(std::memory_order_acquire)) {
      return Result<void, io::ByteIoError>::failure(
          io::ByteIoError::Disconnected);
    }
    close_handle();
    if (aborted_.load(std::memory_order_acquire)) {
      return Result<void, io::ByteIoError>::failure(io::ByteIoError::Aborted);
    }
    offset_ = offset;
    const std::int64_t known = known_size();
    eof_.store(known >= 0 && offset >= known, std::memory_order_release);
    return Result<void, io::ByteIoError>::success();
  }

private:
  enum class ReconnectStatus { Ok, Aborted, Failed };

  void install_stream(http_client::Stream stream) {
    read_ = std::move(stream.read);
    close_ = std::move(stream.close);
    {
      std::lock_guard<std::mutex> lock(cancel_mutex_);
      cancel_fn_ = close_;
    }
    if (aborted_.load(std::memory_order_acquire)) {
      close_handle();
    }
  }

  void close_handle() noexcept {
    std::function<void()> fn;
    {
      std::lock_guard<std::mutex> lock(cancel_mutex_);
      fn = std::move(cancel_fn_);
      cancel_fn_ = nullptr;
    }
    if (fn) {
      try {
        fn();
      } catch (...) {
      }
    }
    read_ = nullptr;
    close_ = nullptr;
  }

  std::int64_t known_size() const {
    std::lock_guard<std::mutex> lock(info_mutex_);
    return info_.size_bytes;
  }

  void set_known_size(std::int64_t total) {
    std::lock_guard<std::mutex> lock(info_mutex_);
    if (info_.size_bytes < 0) {
      info_.size_bytes = total;
    }
  }

  void merge_missing_metadata(const io::StreamInfo &fresh, bool merge_size) {
    std::lock_guard<std::mutex> lock(info_mutex_);
    if (info_.mime_type.empty()) {
      info_.mime_type = fresh.mime_type;
    }
    if (merge_size && info_.size_bytes < 0 && fresh.size_bytes >= 0) {
      info_.size_bytes = fresh.size_bytes;
    }
    if (!info_.etag.has_value() && fresh.etag.has_value()) {
      info_.etag = fresh.etag;
    }
  }

  ReconnectStatus reconnect() {
    if (aborted_.load(std::memory_order_acquire)) {
      return ReconnectStatus::Aborted;
    }
    OpenRequest next = request_;
    next.url = final_url_;
    next.headers = headers_with_range(request_.headers, offset_);
    OpenAttempt attempt = open_http_stream(
        next, [this]() { return aborted_.load(std::memory_order_acquire); });
    if (!attempt.ok) {
      if (attempt.cancelled || aborted_.load(std::memory_order_acquire)) {
        return ReconnectStatus::Aborted;
      }
      return ReconnectStatus::Failed;
    }
    if (aborted_.load(std::memory_order_acquire)) {
      close_http_stream(attempt.opened.stream);
      return ReconnectStatus::Aborted;
    }

    const long status = attempt.opened.status;
    const auto &headers = attempt.opened.headers;
    if (status == 200) {
      // 只有从 0 开始时忽略 Range 的 200 才与当前偏移一致。
      if (offset_ != 0) {
        close_http_stream(attempt.opened.stream);
        return ReconnectStatus::Failed;
      }
      merge_missing_metadata(attempt.opened.metadata, /*merge_size=*/true);
    } else if (status == 206) {
      const auto it = headers.find("content-range");
      if (it == headers.end()) {
        close_http_stream(attempt.opened.stream);
        return ReconnectStatus::Failed;
      }
      const auto range = parse_content_range(it->second);
      if (!range.has_value() || !range->has_range ||
          range->start != offset_) {
        close_http_stream(attempt.opened.stream);
        return ReconnectStatus::Failed;
      }
      const std::int64_t known = known_size();
      if (range->total.has_value()) {
        if (known >= 0 && *range->total != known) {
          close_http_stream(attempt.opened.stream);
          return ReconnectStatus::Failed;
        }
        if (known < 0) {
          set_known_size(*range->total);
        }
      }
      merge_missing_metadata(attempt.opened.metadata, /*merge_size=*/false);
    } else if (status == 416) {
      std::optional<std::int64_t> total;
      if (const auto it = headers.find("content-range");
          it != headers.end()) {
        const auto range = parse_content_range(it->second);
        if (range.has_value() && range->total.has_value()) {
          total = range->total;
        }
      }
      if (!total.has_value()) {
        close_http_stream(attempt.opened.stream);
        return ReconnectStatus::Failed;
      }
      const std::int64_t known = known_size();
      if (known >= 0 && *total != known) {
        close_http_stream(attempt.opened.stream);
        return ReconnectStatus::Failed;
      }
      if (offset_ < *total) {
        close_http_stream(attempt.opened.stream);
        return ReconnectStatus::Failed;
      }
      set_known_size(*total);
      eof_.store(true, std::memory_order_release);
      close_http_stream(attempt.opened.stream);
      request_ = std::move(next);
      final_url_ = std::move(attempt.opened.final_url);
      return ReconnectStatus::Ok;
    } else {
      close_http_stream(attempt.opened.stream);
      return ReconnectStatus::Failed;
    }

    request_ = std::move(next);
    final_url_ = std::move(attempt.opened.final_url);
    install_stream(std::move(attempt.opened.stream));
    if (aborted_.load(std::memory_order_acquire)) {
      close_handle();
      return ReconnectStatus::Aborted;
    }
    return ReconnectStatus::Ok;
  }

  OpenRequest request_;
  std::string final_url_;
  std::int64_t offset_ = 0;
  std::function<long long(char *, std::size_t)> read_;
  std::function<void()> close_;
  mutable std::mutex info_mutex_;
  io::StreamInfo info_;
  std::mutex cancel_mutex_;
  std::function<void()> cancel_fn_;
  std::atomic<bool> aborted_{false};
  std::atomic<bool> failed_{false};
  std::atomic<bool> eof_{false};
};

class SeekableHttpByteReader final : public HttpByteReader,
                                     public io::ISeekableReader {
public:
  using HttpByteReader::HttpByteReader;

  Result<void, io::ByteIoError> seek(std::int64_t offset) override {
    return seek_offset(offset);
  }
};

OpenAttempt open_http_stream(const OpenRequest &request,
                             const std::function<bool()> &cancelled) {
  const auto failed = [](const char *code, std::string message,
                         bool retryable) {
    OpenAttempt attempt;
    attempt.error_code = code;
    attempt.error_message = std::move(message);
    attempt.error_retryable = retryable;
    return attempt;
  };
  const auto was_cancelled = []() {
    OpenAttempt attempt;
    attempt.cancelled = true;
    return attempt;
  };
  const std::int64_t deadline = steady_now_ms() + request.timeout_ms;
  std::string current_url = request.url;
  int redirects = 0;

  while (true) {
    if (cancelled && cancelled()) {
      return was_cancelled();
    }
    http_client::Url parsed;
    if (!http_client::parseUrl(current_url, parsed) || parsed.host.empty()) {
      return failed("provider_unavailable", "url 无效", false);
    }
    const std::int64_t remaining = deadline - steady_now_ms();
    if (remaining <= 0) {
      return failed("timeout", "请求超时", true);
    }
    const std::vector<std::string> hop_headers =
        build_hop_headers(request.headers, request.cookie_jar, current_url);
    http_client::Stream stream;
    try {
      stream = http_client::openStream(
          parsed, parsed.path, hop_headers, remaining,
          /*max_redirects=*/0, /*buffer_bytes=*/0, cancelled);
    } catch (...) {
      return failed("provider_unavailable", "HTTP 请求失败", true);
    }
    if (cancelled && cancelled()) {
      close_http_stream(stream);
      return was_cancelled();
    }
    if (stream.status == 0) {
      const bool timed_out = stream.timed_out || steady_now_ms() >= deadline;
      close_http_stream(stream);
      if (timed_out) {
        return failed("timeout", "请求超时", true);
      }
      return failed("provider_unavailable", "HTTP 请求失败", true);
    }
    if (request.cookie_jar && !stream.set_cookie.empty()) {
      request.cookie_jar->absorb(current_url, stream.set_cookie);
    }
    if (is_redirect_status(stream.status)) {
      const auto headers = normalize_headers(stream.headers);
      const auto location_it = headers.find("location");
      if (location_it != headers.end()) {
        if (redirects >= kMaxRedirects) {
          close_http_stream(stream);
          return failed("provider_unavailable", "重定向次数超过 5 次", false);
        }
        std::string next_url;
        if (!detail::resolve_redirect(parsed, location_it->second, next_url)) {
          close_http_stream(stream);
          return failed("provider_unavailable",
                        "重定向地址无效或协议不受支持", false);
        }
        close_http_stream(stream);
        ++redirects;
        current_url = std::move(next_url);
        continue;
      }
    }

    OpenAttempt attempt;
    try {
      attempt.opened.status = stream.status;
      attempt.opened.headers = normalize_headers(stream.headers);
      attempt.opened.metadata =
          build_stream_info(stream.status, attempt.opened.headers);
      attempt.opened.final_url = current_url;
      attempt.opened.stream = std::move(stream);
      attempt.ok = true;
    } catch (...) {
      close_http_stream(stream);
      close_http_stream(attempt.opened.stream);
      return failed("internal", "无法创建流读取器", false);
    }
    return attempt;
  }
}

struct StreamOpenOutcome {
  bool ok = false;
  std::unique_ptr<HttpByteReader> reader;
  io::StreamInfo metadata;
  long status = 0;
  std::map<std::string, std::string> headers;
  std::string final_url;
  std::string error_code;
  std::string error_message;
  bool error_retryable = false;
};

class PendingStreamOpen final : public PluginAwaitable {
public:
  PendingStreamOpen(std::shared_ptr<PluginExecutor> executor,
                    std::function<void()> on_finish,
                    ByteIoSubmit reader_submit)
      : executor_(std::move(executor)),
        on_finish_(std::move(on_finish)),
        reader_submit_(std::move(reader_submit)) {}

  const std::shared_ptr<PluginExecutor> &executor() const {
    return executor_;
  }

  bool is_cancelled() const noexcept {
    return cancelled_.load(std::memory_order_acquire);
  }

  bool ready() const noexcept override {
    return ready_.load(std::memory_order_acquire);
  }

  bool mark_awaiting() noexcept {
    bool expected = false;
    return awaiting_.compare_exchange_strong(expected, true,
                                             std::memory_order_acq_rel);
  }

  void clear_awaiting() noexcept {
    awaiting_.store(false, std::memory_order_release);
  }

  bool complete(StreamOpenOutcome outcome) {
    std::function<void()> on_finish;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (resolved_ || cancelled_.load(std::memory_order_acquire)) {
        return false;
      }
      if (!outcome.ok) {
        if (outcome.error_code.empty()) {
          outcome.error_code = "internal";
          outcome.error_message = "流打开失败";
          outcome.error_retryable = false;
        }
        result_ok_ = false;
        error_code_ = std::move(outcome.error_code);
        error_message_ = std::move(outcome.error_message);
        error_retryable_ = outcome.error_retryable;
      } else {
        if (!outcome.reader) {
          return false;
        }
        result_ok_ = true;
        reader_ = std::move(outcome.reader);
        metadata_ = std::move(outcome.metadata);
        status_ = outcome.status;
        headers_ = std::move(outcome.headers);
        final_url_ = std::move(outcome.final_url);
      }
      resolved_ = true;
      ready_.store(true, std::memory_order_release);
      if (!on_finish_called_) {
        on_finish_called_ = true;
        on_finish = std::move(on_finish_);
      }
    }
    if (on_finish) {
      try {
        on_finish();
      } catch (...) {
      }
    }
    wake();
    return true;
  }

  void fail(const char *code, std::string message, bool retryable) {
    StreamOpenOutcome outcome;
    outcome.ok = false;
    outcome.error_code = code;
    outcome.error_message = std::move(message);
    outcome.error_retryable = retryable;
    try {
      complete(std::move(outcome));
    } catch (...) {
    }
  }

  void cancel() noexcept override {
    try {
      std::unique_ptr<HttpByteReader> to_close;
      std::function<void()> on_finish;
      bool notify = false;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (taken_) {
          return;
        }
        if (!resolved_) {
          cancelled_.store(true, std::memory_order_release);
          result_ok_ = false;
          error_code_ = "cancelled";
          error_message_ = "请求已取消";
          error_retryable_ = false;
          resolved_ = true;
          ready_.store(true, std::memory_order_release);
          if (!on_finish_called_) {
            on_finish_called_ = true;
            on_finish = std::move(on_finish_);
          }
          notify = true;
        } else if (result_ok_) {
          cancelled_.store(true, std::memory_order_release);
          result_ok_ = false;
          error_code_ = "cancelled";
          error_message_ = "请求已取消";
          error_retryable_ = false;
          to_close = std::move(reader_);
          notify = true;
        } else {
          cancelled_.store(true, std::memory_order_release);
        }
      }
      if (to_close) {
        to_close->abort();
      }
      if (on_finish) {
        on_finish();
      }
      if (notify) {
        wake();
      }
    } catch (...) {
    }
  }

  int push_results(sol::state_view view) override {
    const lua_State *const_lua = view.lua_state();
    lua_State *L = const_cast<lua_State *>(const_lua);
    bool ok = false;
    std::unique_ptr<HttpByteReader> reader;
    io::StreamInfo metadata;
    long status = 0;
    std::map<std::string, std::string> headers;
    std::string final_url;
    std::string code;
    std::string message;
    bool retryable = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      awaiting_.store(false, std::memory_order_release);
      if (!resolved_) {
        code = "internal";
        message = "流打开尚未完成";
      } else if (taken_) {
        code = "invalid_request";
        message = "流打开结果已被取走";
      } else if (!result_ok_) {
        taken_ = true;
        code = error_code_;
        message = error_message_;
        retryable = error_retryable_;
      } else {
        taken_ = true;
        ok = true;
        reader = std::move(reader_);
        metadata = metadata_;
        status = status_;
        headers = headers_;
        final_url = final_url_;
      }
    }
    if (!ok) {
      return reject(L, code.c_str(), message, retryable);
    }
    try {
      sol::object reader_object =
          wrap_byte_reader(view, executor_, std::move(reader), reader_submit_);
      sol::table result = view.create_table(0, 5);
      result["reader"] = reader_object;
      result["metadata"] = make_stream_info_table(view, metadata);
      result["status"] = static_cast<lua_Integer>(status);
      sol::table headers_table = view.create_table();
      for (const auto &entry : headers) {
        headers_table[entry.first] = entry.second;
      }
      result["headers"] = headers_table;
      result["final_url"] = final_url;
      sol::stack::push(L, result);
      sol::stack::push(L, sol::lua_nil);
      return 2;
    } catch (...) {
      return reject(L, "internal", "无法构造流打开结果");
    }
  }

private:
  void wake() noexcept {
    if (!executor_) {
      return;
    }
    try {
      executor_->post([] {});
    } catch (...) {
    }
  }

  std::shared_ptr<PluginExecutor> executor_;
  std::function<void()> on_finish_;
  ByteIoSubmit reader_submit_;
  std::mutex mutex_;
  std::atomic<bool> ready_{false};
  std::atomic<bool> awaiting_{false};
  std::atomic<bool> cancelled_{false};
  bool resolved_ = false;
  bool result_ok_ = false;
  bool taken_ = false;
  bool on_finish_called_ = false;
  std::unique_ptr<HttpByteReader> reader_;
  io::StreamInfo metadata_;
  long status_ = 0;
  std::map<std::string, std::string> headers_;
  std::string final_url_;
  std::string error_code_;
  std::string error_message_;
  bool error_retryable_ = false;
};

void execute_open(const std::shared_ptr<PendingStreamOpen> &pending,
                  OpenRequest request) {
  OpenAttempt attempt = open_http_stream(
      request, [pending]() { return pending->is_cancelled(); });
  if (!attempt.ok) {
    if (attempt.cancelled) {
      return;
    }
    pending->fail(attempt.error_code, attempt.error_message,
                  attempt.error_retryable);
    return;
  }

  StreamOpenOutcome outcome;
  try {
    outcome.headers = attempt.opened.headers;
    outcome.metadata = attempt.opened.metadata;
    outcome.status = attempt.opened.status;
    outcome.final_url = attempt.opened.final_url;
    if (outcome.metadata.seekable) {
      outcome.reader = std::make_unique<SeekableHttpByteReader>(
          std::move(request), std::move(attempt.opened));
    } else {
      outcome.reader = std::make_unique<HttpByteReader>(
          std::move(request), std::move(attempt.opened));
    }
    outcome.ok = true;
  } catch (...) {
    close_http_stream(attempt.opened.stream);
    pending->fail("internal", "无法创建流读取器", false);
    return;
  }
  try {
    pending->complete(std::move(outcome));
  } catch (...) {
    // complete 失败时 outcome 已在栈上析构，reader 析构会自动关闭流。
  }
}

constexpr const char *kStreamOpenMeta = "musicd.http.stream_open";
using StreamOpenPtr = std::shared_ptr<PendingStreamOpen>;

StreamOpenPtr *stream_open_at(lua_State *L, int index) {
  return static_cast<StreamOpenPtr *>(
      luaL_testudata(L, index, kStreamOpenMeta));
}

void push_stream_open_handle(lua_State *L, StreamOpenPtr pending) {
  void *memory = lua_newuserdatauv(L, sizeof(StreamOpenPtr), 0);
  new (memory) StreamOpenPtr(std::move(pending));
  sol::object metatable = sol::state_view(L).registry()[kStreamOpenMeta];
  sol::stack::push(L, metatable);
  lua_setmetatable(L, -2);
}

int lua_stream_open_await(lua_State *L) {
  StreamOpenPtr *slot = stream_open_at(L, 1);
  if (slot == nullptr || !*slot) {
    return reject(L, "internal", "无效的流打开句柄");
  }
  PendingStreamOpen *pending = slot->get();
  if (!pending->mark_awaiting()) {
    return reject(L, "invalid_request", "该请求已在等待中");
  }
  int count = 0;
  if (PluginExecutor *executor = pending->executor().get()) {
    count = executor->await(*slot);
  }
  if (count == 0 && pending->ready()) {
    count = pending->push_results(sol::state_view(L));
  }
  pending->clear_awaiting();
  if (count == 0) {
    return reject(L, "internal", "无法等待流打开结果");
  }
  return count;
}

int lua_stream_open_cancel(lua_State *L) {
  StreamOpenPtr *slot = stream_open_at(L, 1);
  if (slot != nullptr && *slot) {
    (*slot)->cancel();
  }
  return 0;
}

int lua_stream_open_gc(lua_State *L) {
  StreamOpenPtr *slot = stream_open_at(L, 1);
  if (slot != nullptr) {
    if (*slot) {
      (*slot)->cancel();
    }
    std::destroy_at(slot);
  }
  return 0;
}

void ensure_stream_open_metatable(sol::state_view view) {
  sol::table registry = view.registry();
  const sol::object existing = registry.get<sol::object>(kStreamOpenMeta);
  if (existing.get_type() == sol::type::table) {
    return;
  }
  sol::table metatable = view.create_table();
  metatable["await"] = &lua_stream_open_await;
  metatable["cancel"] = &lua_stream_open_cancel;
  metatable["__index"] = metatable;
  metatable["__gc"] = &lua_stream_open_gc;
  metatable["__metatable"] = std::string(kStreamOpenMeta);
  registry[kStreamOpenMeta] = metatable;
}

constexpr const char *kCookieJarMeta = "musicd.http.cookie_jar";
using CookieJarPtr = std::shared_ptr<http_client::CookieJar>;

CookieJarPtr *cookie_jar_at(lua_State *L, int index) {
  return static_cast<CookieJarPtr *>(
      luaL_testudata(L, index, kCookieJarMeta));
}

void push_cookie_jar_handle(lua_State *L, CookieJarPtr jar) {
  void *memory = lua_newuserdatauv(L, sizeof(CookieJarPtr), 0);
  new (memory) CookieJarPtr(std::move(jar));
  sol::object metatable = sol::state_view(L).registry()[kCookieJarMeta];
  sol::stack::push(L, metatable);
  lua_setmetatable(L, -2);
}

CookieJarPtr resolve_cookie_jar(lua_State *L, sol::table spec,
                                const CookieJarPtr &default_jar, bool &ok) {
  ok = false;
  const int top = lua_gettop(L);
  sol::stack::push(L, spec);
  lua_pushliteral(L, "cookie_jar");
  lua_rawget(L, -2);
  const int type = lua_type(L, -1);
  CookieJarPtr jar;
  if (type == LUA_TNIL) {
    jar = default_jar;
    ok = true;
  } else {
    CookieJarPtr *slot = cookie_jar_at(L, -1);
    if (slot != nullptr && *slot) {
      jar = *slot;
      ok = true;
    }
  }
  lua_settop(L, top);
  return jar;
}

int lua_cookie_jar_clear(lua_State *L) {
  if (lua_gettop(L) != 1) {
    return reject(L, "invalid_request", "clear 不接受参数");
  }
  CookieJarPtr *slot = cookie_jar_at(L, 1);
  if (slot == nullptr || !*slot) {
    return reject(L, "invalid_request", "无效的 cookie jar 句柄");
  }
  (*slot)->clear();
  lua_pushboolean(L, 1);
  return 1;
}

int lua_cookie_jar_dump(lua_State *L) {
  if (lua_gettop(L) != 1) {
    return reject(L, "invalid_request", "dump 不接受参数");
  }
  CookieJarPtr *slot = cookie_jar_at(L, 1);
  if (slot == nullptr || !*slot) {
    return reject(L, "invalid_request", "无效的 cookie jar 句柄");
  }
  std::vector<std::string> lines;
  std::string error;
  if (!(*slot)->dump(lines, error)) {
    return reject(L, "internal", error.empty() ? "读取 cookie 失败" : error);
  }
  lua_createtable(L, static_cast<int>(lines.size()), 0);
  for (std::size_t i = 0; i < lines.size(); ++i) {
    lua_pushlstring(L, lines[i].data(), lines[i].size());
    lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
  }
  return 1;
}

int lua_cookie_jar_load(lua_State *L) {
  if (lua_gettop(L) != 2 || lua_type(L, 2) != LUA_TTABLE) {
    return reject(L, "invalid_request", "load 需要 cookie 行数组");
  }
  CookieJarPtr *slot = cookie_jar_at(L, 1);
  if (slot == nullptr || !*slot) {
    return reject(L, "invalid_request", "无效的 cookie jar 句柄");
  }
  const lua_Unsigned count = lua_rawlen(L, 2);
  std::vector<std::string> lines;
  lines.reserve(static_cast<std::size_t>(count));
  for (lua_Unsigned i = 1; i <= count; ++i) {
    lua_rawgeti(L, 2, static_cast<lua_Integer>(i));
    if (lua_type(L, -1) != LUA_TSTRING) {
      lua_pop(L, 1);
      return reject(L, "invalid_request", "cookie 行必须是字符串");
    }
    std::size_t length = 0;
    const char *data = lua_tolstring(L, -1, &length);
    lines.emplace_back(data, length);
    lua_pop(L, 1);
  }
  std::string error;
  if (!(*slot)->load(lines, error)) {
    return reject(L, "invalid_request",
                  error.empty() ? "cookie 行格式非法" : error);
  }
  lua_pushboolean(L, 1);
  return 1;
}

int lua_cookie_jar_set_cookie(lua_State *L) {
  if (lua_gettop(L) != 3 || lua_type(L, 2) != LUA_TSTRING ||
      lua_type(L, 3) != LUA_TSTRING) {
    return reject(L, "invalid_request",
                  "set_cookie 需要 url 和 Set-Cookie 字符串");
  }
  CookieJarPtr *slot = cookie_jar_at(L, 1);
  if (slot == nullptr || !*slot) {
    return reject(L, "invalid_request", "无效的 cookie jar 句柄");
  }
  std::size_t url_length = 0;
  std::size_t header_length = 0;
  const char *url_data = lua_tolstring(L, 2, &url_length);
  const char *header_data = lua_tolstring(L, 3, &header_length);
  std::string error;
  if (!(*slot)->set_cookie(std::string(url_data, url_length),
                           std::string(header_data, header_length), error)) {
    return reject(L, "invalid_request",
                  error.empty() ? "Set-Cookie 格式非法" : error);
  }
  lua_pushboolean(L, 1);
  return 1;
}

int lua_cookie_jar_cookie_header(lua_State *L) {
  if (lua_gettop(L) != 2 || lua_type(L, 2) != LUA_TSTRING) {
    return reject(L, "invalid_request", "cookie_header 需要 url 字符串");
  }
  CookieJarPtr *slot = cookie_jar_at(L, 1);
  if (slot == nullptr || !*slot) {
    return reject(L, "invalid_request", "无效的 cookie jar 句柄");
  }
  std::size_t url_length = 0;
  const char *url_data = lua_tolstring(L, 2, &url_length);
  std::string header;
  std::string error;
  if (!(*slot)->cookie_header(std::string(url_data, url_length), header,
                              error)) {
    return reject(L, "invalid_request",
                  error.empty() ? "url 或 cookie 状态非法" : error);
  }
  lua_pushlstring(L, header.data(), header.size());
  return 1;
}

int lua_cookie_jar_gc(lua_State *L) {
  CookieJarPtr *slot = cookie_jar_at(L, 1);
  if (slot != nullptr) {
    std::destroy_at(slot);
  }
  return 0;
}

void ensure_cookie_jar_metatable(sol::state_view view) {
  sol::table registry = view.registry();
  const sol::object existing = registry.get<sol::object>(kCookieJarMeta);
  if (existing.get_type() == sol::type::table) {
    return;
  }
  sol::table metatable = view.create_table();
  metatable["clear"] = &lua_cookie_jar_clear;
  metatable["dump"] = &lua_cookie_jar_dump;
  metatable["load"] = &lua_cookie_jar_load;
  metatable["set_cookie"] = &lua_cookie_jar_set_cookie;
  metatable["cookie_header"] = &lua_cookie_jar_cookie_header;
  metatable["__index"] = metatable;
  metatable["__gc"] = &lua_cookie_jar_gc;
  metatable["__metatable"] = std::string(kCookieJarMeta);
  registry[kCookieJarMeta] = metatable;
}

} // namespace

struct HttpModule::Impl {
  struct PluginState : std::enable_shared_from_this<PluginState> {
    Impl *owner = nullptr;
    std::string plugin_id;
    std::shared_ptr<PluginExecutor> executor;
    std::mutex mutex;
    bool closed = false;
    std::size_t inflight = 0;
    std::size_t max_pending = 32;
    std::weak_ptr<HttpWorkerPool> stream_pool;
    std::shared_ptr<http_client::CookieJar> default_cookie_jar;
    std::vector<std::weak_ptr<PendingRequest>> requests;
    std::vector<std::weak_ptr<PendingStreamOpen>> stream_opens;
  };

  explicit Impl(Options options)
      : options_(std::move(options)),
        pool_(options_.worker_threads),
        stream_pool_(
            std::make_shared<HttpWorkerPool>(options_.stream_worker_threads)) {}

  ~Impl() {
    close();
  }

  Status install(const PluginModuleContext &ctx) {
    sol::table host = ctx.host_table;
    if (!host.valid() || !ctx.executor) {
      return Status::failure(
          Error::make(ErrorCode::Internal, "无效的插件模块上下文"));
    }
    auto state = std::make_shared<PluginState>();
    state->owner = this;
    state->plugin_id = ctx.plugin_id;
    state->executor = ctx.executor;
    state->max_pending = options_.max_pending_per_plugin;
    state->stream_pool = stream_pool_;
    state->default_cookie_jar = std::make_shared<http_client::CookieJar>();
    {
      std::lock_guard<std::mutex> lock(states_mutex_);
      if (states_.find(ctx.plugin_id) != states_.end()) {
        return Status::failure(
            Error::make(ErrorCode::Internal, "该插件已安装 host.http"));
      }
      states_.emplace(ctx.plugin_id, state);
    }

    sol::state_view lua = ctx.lua;
    ensure_pending_metatable(lua);
    ensure_stream_open_metatable(lua);
    ensure_cookie_jar_metatable(lua);
    PluginState *raw = state.get();
    sol::table http = lua.create_table();
    http["request"] = [raw](sol::this_state ts,
                            sol::variadic_args args) -> sol::variadic_results {
      return lua_request(ts.lua_state(), raw, args);
    };
    http["open_stream"] =
        [raw](sol::this_state ts,
              sol::variadic_args args) -> sol::variadic_results {
      return lua_open_stream(ts.lua_state(), raw, args);
    };
    http["new_cookie_jar"] =
        [](sol::this_state ts, sol::variadic_args args)
            -> sol::variadic_results {
      sol::state_view view = ts;
      if (args.size() != 0) {
        return reject_view(view, "invalid_request",
                           "new_cookie_jar 不接受参数");
      }
      auto jar = std::make_shared<http_client::CookieJar>();
      push_cookie_jar_handle(view.lua_state(), std::move(jar));
      sol::variadic_results out;
      out.push_back(sol::stack::pop<sol::object>(view.lua_state()));
      return out;
    };
    http["default_cookie_jar"] =
        [raw](sol::this_state ts, sol::variadic_args args)
            -> sol::variadic_results {
      sol::state_view view = ts;
      if (args.size() != 0) {
        return reject_view(view, "invalid_request",
                           "default_cookie_jar 不接受参数");
      }
      if (raw == nullptr || !raw->default_cookie_jar) {
        return reject_view(view, "internal", "缺少插件状态");
      }
      push_cookie_jar_handle(view.lua_state(), raw->default_cookie_jar);
      sol::variadic_results out;
      out.push_back(sol::stack::pop<sol::object>(view.lua_state()));
      return out;
    };
    host["http"] = http;
    return Status::success();
  }

  Status commit(const PluginModuleContext &) {
    return Status::success();
  }

  void discard(const PluginModuleContext &ctx) noexcept {
    try {
      std::shared_ptr<PluginState> state;
      {
        std::lock_guard<std::mutex> lock(states_mutex_);
        const auto it = states_.find(ctx.plugin_id);
        if (it != states_.end()) {
          state = it->second;
        }
      }
      if (state) {
        cancel_state(*state);
      }
      cleanup_byte_io(ctx.lua);
    } catch (...) {
    }
  }

  void close() noexcept {
    try {
      std::vector<std::shared_ptr<PluginState>> states;
      {
        std::lock_guard<std::mutex> lock(states_mutex_);
        for (auto &entry : states_) {
          states.push_back(entry.second);
        }
        states_.clear();
      }
      for (auto &state : states) {
        cancel_state(*state);
      }
      if (stream_pool_) {
        stream_pool_->stop();
      }
      pool_.stop();
    } catch (...) {
    }
  }

  void execute(PendingPtr pending, PendingRequest::Request request) {
    const std::int64_t deadline = steady_now_ms() + request.timeout_ms;
    std::string current_url = request.url;
    std::string method = request.method;
    std::string body = request.body;
    int redirects = 0;

    for (;;) {
      if (pending->is_cancelled()) {
        return;
      }
      http_client::Url parsed;
      if (!http_client::isHttpUrl(current_url) ||
          !http_client::parseUrl(current_url, parsed) || parsed.host.empty()) {
        pending->fail({"invalid_request", "URL 无效", false});
        return;
      }
      const std::int64_t remaining = deadline - steady_now_ms();
      if (remaining <= 0) {
        pending->fail({"timeout", "请求超时", true});
        return;
      }
      const std::vector<std::string> hop_headers =
          build_hop_headers(request.headers, request.cookie_jar, current_url);

      std::unique_ptr<http_client::HttpTransport> transport;
      try {
        if (options_.transport_factory) {
          transport = options_.transport_factory(parsed);
        } else {
          transport = std::make_unique<http_client::Client>(parsed);
        }
      } catch (...) {
        pending->fail({"internal", "创建 HTTP 传输失败", false});
        return;
      }
      if (!transport) {
        pending->fail({"internal", "创建 HTTP 传输失败", false});
        return;
      }

      http_client::Response response;
      try {
        response = transport->request(
            method, parsed.path, hop_headers, body,
            [pending]() { return pending->is_cancelled(); }, remaining);
      } catch (...) {
        pending->fail({"internal", "HTTP 请求异常", false});
        return;
      }
      if (pending->is_cancelled()) {
        return;
      }
      if (response.transport_error != http_client::TransportError::None) {
        switch (response.transport_error) {
        case http_client::TransportError::Timeout:
          pending->fail({"timeout", "请求超时", true});
          break;
        case http_client::TransportError::Cancelled:
          pending->fail({"cancelled", "请求已取消", false});
          break;
        case http_client::TransportError::Dns:
          pending->fail({"provider_unavailable", "DNS 解析失败", true});
          break;
        case http_client::TransportError::Connect:
          pending->fail({"provider_unavailable", "连接失败", true});
          break;
        case http_client::TransportError::Tls:
          pending->fail({"provider_unavailable", "TLS 握手失败", true});
          break;
        case http_client::TransportError::Other:
        case http_client::TransportError::None:
        default:
          pending->fail({"provider_unavailable", "HTTP 请求失败", true});
          break;
        }
        return;
      }
      if (response.status == 0) {
        if (steady_now_ms() >= deadline) {
          pending->fail({"timeout", "请求超时", true});
        } else {
          pending->fail({"provider_unavailable", "HTTP 请求失败", true});
        }
        return;
      }
      if (request.cookie_jar && !response.set_cookie.empty()) {
        request.cookie_jar->absorb(current_url, response.set_cookie);
      }

      if (is_redirect_status(response.status)) {
        bool has_location = false;
        std::string location;
        for (const auto &entry : response.headers) {
          if (lower_ascii(entry.first) == "location") {
            location = entry.second;
            has_location = true;
          }
        }
        if (!has_location) {
          pending->complete(make_response(response, current_url));
          return;
        }
        if (redirects >= kMaxRedirects) {
          pending->fail(
              {"provider_unavailable", "重定向次数超过 5 次", false});
          return;
        }
        std::string next_url;
        if (!detail::resolve_redirect(parsed, location, next_url)) {
          pending->fail({"provider_unavailable",
                         "重定向地址无效或协议不受支持", false});
          return;
        }
        ++redirects;
        if ((response.status == 301 || response.status == 302 ||
             response.status == 303) &&
            method == "POST") {
          method = "GET";
          body.clear();
        }
        current_url = next_url;
        continue;
      }

      pending->complete(make_response(response, current_url));
      return;
    }
  }

  void cancel_state(PluginState &state) noexcept {
    std::vector<PendingPtr> to_cancel;
    std::vector<StreamOpenPtr> opens_to_cancel;
    {
      std::lock_guard<std::mutex> lock(state.mutex);
      state.closed = true;
      for (auto &weak : state.requests) {
        if (auto pending = weak.lock()) {
          to_cancel.push_back(std::move(pending));
        }
      }
      state.requests.clear();
      for (auto &weak : state.stream_opens) {
        if (auto pending = weak.lock()) {
          opens_to_cancel.push_back(std::move(pending));
        }
      }
      state.stream_opens.clear();
    }
    for (auto &pending : to_cancel) {
      pending->cancel();
    }
    for (auto &pending : opens_to_cancel) {
      pending->cancel();
    }
  }

  static sol::variadic_results reject_view(sol::state_view view,
                                           const char *code,
                                           const std::string &message,
                                           bool retryable = false) {
    sol::variadic_results out;
    out.push_back(sol::object(view.lua_state(), sol::lua_nil));
    sol::table error = view.create_table(0, 3);
    error["code"] = std::string(code);
    error["message"] = message;
    error["retryable"] = retryable;
    out.push_back(error);
    return out;
  }

  static sol::variadic_results request_handle(lua_State *L,
                                              PendingPtr pending) {
    push_handle(L, std::move(pending));
    sol::variadic_results out;
    out.push_back(sol::stack::pop<sol::object>(L));
    return out;
  }

  static sol::variadic_results stream_open_handle(lua_State *L,
                                                  StreamOpenPtr pending) {
    push_stream_open_handle(L, std::move(pending));
    sol::variadic_results out;
    out.push_back(sol::stack::pop<sol::object>(L));
    return out;
  }

  static ByteIoSubmit
  make_stream_reader_submit(const std::shared_ptr<PluginState> &state) {
    std::weak_ptr<PluginState> weak_state = state;
    return [weak_state](std::function<void()> task) -> bool {
      auto locked = weak_state.lock();
      if (!locked) {
        return false;
      }
      std::shared_ptr<HttpWorkerPool> pool;
      {
        std::lock_guard<std::mutex> lock(locked->mutex);
        if (locked->closed || !locked->executor ||
            !locked->executor->alive()) {
          return false;
        }
        if (locked->inflight >= locked->max_pending) {
          return false;
        }
        ++locked->inflight;
        pool = locked->stream_pool.lock();
      }
      if (!pool) {
        std::lock_guard<std::mutex> lock(locked->mutex);
        if (locked->inflight > 0) {
          --locked->inflight;
        }
        return false;
      }
      bool submitted = false;
      try {
        submitted = pool->submit(
            [weak_state, task = std::move(task)]() mutable {
              try {
                if (task) {
                  task();
                }
              } catch (...) {
              }
              if (auto owner = weak_state.lock()) {
                std::lock_guard<std::mutex> lock(owner->mutex);
                if (owner->inflight > 0) {
                  --owner->inflight;
                }
              }
            });
      } catch (...) {
        submitted = false;
      }
      if (!submitted) {
        std::lock_guard<std::mutex> lock(locked->mutex);
        if (locked->inflight > 0) {
          --locked->inflight;
        }
      }
      return submitted;
    };
  }

  static sol::variadic_results lua_request(lua_State *L, PluginState *raw,
                                           sol::variadic_args args) {
    sol::state_view view(L);
    if (raw == nullptr) {
      return reject_view(view, "internal", "缺少插件状态");
    }
    if (args.size() < 1) {
      return reject_view(view, "invalid_request",
                         "http.request 需要一个表参数");
    }
    const sol::object arg0 = args[0];
    if (arg0.get_type() != sol::type::table) {
      return reject_view(view, "invalid_request",
                         "http.request 需要一个表参数");
    }
    const sol::table spec = arg0.as<sol::table>();

    PendingRequest::Request request;

    const sol::object method_obj = spec.get<sol::object>("method");
    if (method_obj.get_type() == sol::type::lua_nil) {
      request.method = "GET";
    } else if (method_obj.get_type() == sol::type::string) {
      request.method = method_obj.as<std::string>();
    } else {
      return reject_view(view, "invalid_request", "method 必须是字符串");
    }
    if (!valid_token(request.method)) {
      return reject_view(view, "invalid_request", "method 非法");
    }

    const sol::object url_obj = spec.get<sol::object>("url");
    if (url_obj.get_type() != sol::type::string) {
      return reject_view(view, "invalid_request", "url 必须是字符串");
    }
    request.url = url_obj.as<std::string>();
    if (request.url.empty() || has_disallowed_url_char(request.url)) {
      return reject_view(view, "invalid_request", "url 非法");
    }
    {
      http_client::Url parsed;
      if (!http_client::isHttpUrl(request.url) ||
          !http_client::parseUrl(request.url, parsed) ||
          parsed.host.empty()) {
        return reject_view(view, "invalid_request",
                      "url 必须是有效的 http/https URL");
      }
    }

    const sol::object headers_obj = spec.get<sol::object>("headers");
    if (headers_obj.get_type() == sol::type::lua_nil) {
      // 未提供请求头。
    } else if (headers_obj.get_type() != sol::type::table) {
      return reject_view(view, "invalid_request", "headers 必须是表");
    } else {
      const sol::table headers = headers_obj.as<sol::table>();
      for (const auto &entry : headers) {
        const sol::object &key_obj = entry.first;
        const sol::object &value_obj = entry.second;
        if (key_obj.get_type() != sol::type::string ||
            value_obj.get_type() != sol::type::string) {
          return reject_view(view, "invalid_request",
                        "headers 的键和值必须是字符串");
        }
        const std::string key = key_obj.as<std::string>();
        const std::string value = value_obj.as<std::string>();
        if (!valid_token(key)) {
          return reject_view(view, "invalid_request", "请求头名称非法");
        }
        if (contains_crlf(value)) {
          return reject_view(view, "invalid_request", "请求头值不能包含换行");
        }
        request.headers.push_back(key + ": " + value);
      }
    }

    const sol::object body_obj = spec.get<sol::object>("body");
    if (body_obj.get_type() == sol::type::lua_nil) {
      // 无请求体。
    } else if (body_obj.get_type() == sol::type::string) {
      request.body = body_obj.as<std::string>();
    } else {
      return reject_view(view, "invalid_request", "body 必须是字符串");
    }

    const sol::object timeout_obj = spec.get<sol::object>("timeout_ms");
    if (timeout_obj.get_type() == sol::type::lua_nil) {
      request.timeout_ms = 10000;
    } else if (!sol::utility::is_integer(timeout_obj)) {
      return reject_view(view, "invalid_request", "timeout_ms 必须是正整数");
    } else {
      const lua_Integer timeout = timeout_obj.as<lua_Integer>();
      if (timeout <= 0) {
        return reject_view(view, "invalid_request", "timeout_ms 必须是正整数");
      }
      request.timeout_ms = static_cast<std::int64_t>(timeout);
    }

    bool jar_ok = false;
    request.cookie_jar =
        resolve_cookie_jar(L, spec, raw->default_cookie_jar, jar_ok);
    if (!jar_ok) {
      return reject_view(view, "invalid_request",
                         "cookie_jar 必须是 cookie jar 句柄");
    }

    std::shared_ptr<PluginState> state;
    try {
      state = raw->shared_from_this();
    } catch (...) {
      return reject_view(view, "internal", "插件状态已失效");
    }

    bool accepted = false;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      const bool closed =
          state->closed || !state->executor || !state->executor->alive();
      if (!closed) {
        if (state->inflight >= state->max_pending) {
          return reject_view(view, "rate_limited", "未完成的 HTTP 请求过多", true);
        }
        ++state->inflight;
        accepted = true;
      }
    }

    if (!accepted) {
      auto pending = std::make_shared<PendingRequest>(state->executor, nullptr);
      pending->cancel();
      return request_handle(L, std::move(pending));
    }

    std::weak_ptr<PluginState> weak_state = state;
    auto on_finish = [weak_state]() {
      if (auto locked = weak_state.lock()) {
        std::lock_guard<std::mutex> lock(locked->mutex);
        if (locked->inflight > 0) {
          --locked->inflight;
        }
      }
    };
    PendingPtr pending;
    try {
      pending =
          std::make_shared<PendingRequest>(state->executor, std::move(on_finish));
    } catch (...) {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->inflight > 0) {
        --state->inflight;
      }
      return reject_view(view, "internal", "创建请求失败");
    }
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      state->requests.erase(
          std::remove_if(state->requests.begin(), state->requests.end(),
                         [](const std::weak_ptr<PendingRequest> &weak) {
                           return weak.expired();
                         }),
          state->requests.end());
      state->requests.push_back(pending);
    }

    bool submitted = false;
    try {
      Impl *owner = state->owner;
      submitted = owner->pool_.submit(
          [owner, pending, request = std::move(request)]() mutable {
            owner->execute(std::move(pending), std::move(request));
          });
    } catch (...) {
      submitted = false;
    }
    if (!submitted) {
      pending->cancel();
    }
    state->executor->track(pending);
    return request_handle(L, std::move(pending));
  }

  static sol::variadic_results lua_open_stream(lua_State *L, PluginState *raw,
                                               sol::variadic_args args) {
    sol::state_view view(L);
    if (raw == nullptr) {
      return reject_view(view, "internal", "缺少插件状态");
    }
    if (args.size() < 1) {
      return reject_view(view, "invalid_request",
                         "http.open_stream 需要一个表参数");
    }
    const sol::object arg0 = args[0];
    if (arg0.get_type() != sol::type::table) {
      return reject_view(view, "invalid_request",
                         "http.open_stream 需要一个表参数");
    }
    const sol::table spec = arg0.as<sol::table>();

    const sol::object method_obj = spec.get<sol::object>("method");
    if (method_obj.get_type() != sol::type::lua_nil) {
      return reject_view(view, "invalid_request",
                         "http.open_stream 仅支持 GET，不接受 method");
    }
    const sol::object body_obj = spec.get<sol::object>("body");
    if (body_obj.get_type() != sol::type::lua_nil) {
      return reject_view(view, "invalid_request",
                         "http.open_stream 不接受 body");
    }

    OpenRequest request;

    const sol::object url_obj = spec.get<sol::object>("url");
    if (url_obj.get_type() != sol::type::string) {
      return reject_view(view, "invalid_request", "url 必须是字符串");
    }
    request.url = url_obj.as<std::string>();
    if (request.url.empty() || has_disallowed_url_char(request.url)) {
      return reject_view(view, "invalid_request", "url 非法");
    }
    {
      http_client::Url parsed;
      if (!http_client::isHttpUrl(request.url) ||
          !http_client::parseUrl(request.url, parsed) ||
          parsed.host.empty()) {
        return reject_view(view, "invalid_request",
                           "url 必须是有效的 http/https URL");
      }
    }

    const sol::object headers_obj = spec.get<sol::object>("headers");
    if (headers_obj.get_type() == sol::type::lua_nil) {
      // 未提供请求头。
    } else if (headers_obj.get_type() != sol::type::table) {
      return reject_view(view, "invalid_request", "headers 必须是表");
    } else {
      const sol::table headers = headers_obj.as<sol::table>();
      for (const auto &entry : headers) {
        const sol::object &key_obj = entry.first;
        const sol::object &value_obj = entry.second;
        if (key_obj.get_type() != sol::type::string ||
            value_obj.get_type() != sol::type::string) {
          return reject_view(view, "invalid_request",
                             "headers 的键和值必须是字符串");
        }
        const std::string key = key_obj.as<std::string>();
        const std::string value = value_obj.as<std::string>();
        if (!valid_token(key)) {
          return reject_view(view, "invalid_request", "请求头名称非法");
        }
        if (contains_crlf(value)) {
          return reject_view(view, "invalid_request", "请求头值不能包含换行");
        }
        request.headers.push_back(key + ": " + value);
      }
    }

    const sol::object timeout_obj = spec.get<sol::object>("timeout_ms");
    if (timeout_obj.get_type() == sol::type::lua_nil) {
      request.timeout_ms = 10000;
    } else if (!sol::utility::is_integer(timeout_obj)) {
      return reject_view(view, "invalid_request", "timeout_ms 必须是正整数");
    } else {
      const lua_Integer timeout = timeout_obj.as<lua_Integer>();
      if (timeout <= 0) {
        return reject_view(view, "invalid_request", "timeout_ms 必须是正整数");
      }
      request.timeout_ms = static_cast<std::int64_t>(timeout);
    }

    bool jar_ok = false;
    request.cookie_jar =
        resolve_cookie_jar(L, spec, raw->default_cookie_jar, jar_ok);
    if (!jar_ok) {
      return reject_view(view, "invalid_request",
                         "cookie_jar 必须是 cookie jar 句柄");
    }

    std::shared_ptr<PluginState> state;
    try {
      state = raw->shared_from_this();
    } catch (...) {
      return reject_view(view, "internal", "插件状态已失效");
    }

    bool accepted = false;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      const bool closed =
          state->closed || !state->executor || !state->executor->alive();
      if (!closed) {
        if (state->inflight >= state->max_pending) {
          return reject_view(view, "rate_limited", "未完成的 HTTP 请求过多", true);
        }
        ++state->inflight;
        accepted = true;
      }
    }

    if (!accepted) {
      auto pending =
          std::make_shared<PendingStreamOpen>(state->executor, nullptr,
                                              ByteIoSubmit{});
      pending->cancel();
      return stream_open_handle(L, std::move(pending));
    }

    std::weak_ptr<PluginState> weak_state = state;
    auto on_finish = [weak_state]() {
      if (auto locked = weak_state.lock()) {
        std::lock_guard<std::mutex> lock(locked->mutex);
        if (locked->inflight > 0) {
          --locked->inflight;
        }
      }
    };
    ByteIoSubmit reader_submit = make_stream_reader_submit(state);
    StreamOpenPtr pending;
    try {
      pending = std::make_shared<PendingStreamOpen>(
          state->executor, std::move(on_finish), std::move(reader_submit));
    } catch (...) {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->inflight > 0) {
        --state->inflight;
      }
      return reject_view(view, "internal", "创建流打开请求失败");
    }
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      state->stream_opens.erase(
          std::remove_if(state->stream_opens.begin(), state->stream_opens.end(),
                         [](const std::weak_ptr<PendingStreamOpen> &weak) {
                           return weak.expired();
                         }),
          state->stream_opens.end());
      state->stream_opens.push_back(pending);
    }

    bool submitted = false;
    try {
      if (auto pool = state->stream_pool.lock()) {
        submitted = pool->submit(
            [pending, request = std::move(request)]() mutable {
              try {
                execute_open(pending, std::move(request));
              } catch (...) {
                pending->fail("internal", "HTTP 请求失败", false);
              }
            });
      }
    } catch (...) {
      submitted = false;
    }
    if (!submitted) {
      pending->cancel();
    }
    state->executor->track(pending);
    std::weak_ptr<PendingStreamOpen> weak_pending = pending;
    state->executor->bind_coroutine_cleanup([weak_pending]() {
      if (auto locked = weak_pending.lock()) {
        locked->cancel();
      }
    });
    return stream_open_handle(L, std::move(pending));
  }

  Options options_;
  HttpWorkerPool pool_;
  std::shared_ptr<HttpWorkerPool> stream_pool_;
  std::mutex states_mutex_;
  std::map<std::string, std::shared_ptr<PluginState>> states_;
};

HttpModule::HttpModule() : HttpModule(Options()) {}

HttpModule::HttpModule(Options options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

HttpModule::~HttpModule() {
  if (impl_) {
    impl_->close();
  }
}

Status HttpModule::install(const PluginModuleContext &ctx) {
  return impl_->install(ctx);
}

Status HttpModule::commit(const PluginModuleContext &ctx) {
  return impl_->commit(ctx);
}

void HttpModule::discard(const PluginModuleContext &ctx) noexcept {
  impl_->discard(ctx);
}

void HttpModule::close() noexcept {
  impl_->close();
}

} // namespace musicd::plugin
