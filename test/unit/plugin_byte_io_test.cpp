// Lua 字节对象与 host.http 流式打开测试。
//
// 字节对象测试通过 PluginHost 的临时插件运行 Lua 脚本，覆盖内存 reader/writer
// 的异步操作、seek/metadata、错误映射、句柄转交 C++ 等契约。HTTP 测试使用
// 本机监听的真实 POSIX HTTP 服务，覆盖 open_stream 的结果表、元数据推导、
// 状态码、重定向、超时、取消以及阻塞 read 的 close 中断。

#include "plugin/byte_io.h"
#include "plugin/http/http_module.h"
#include "plugin/plugin_host.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <gtest/gtest.h>
#include <sol/sol.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;

using musicd::ErrorCode;
using musicd::Status;
using musicd::error_code_name;
using musicd::io::IByteReader;
using musicd::io::IByteWriter;
using musicd::plugin::HttpModule;
using musicd::plugin::LoadResult;
using musicd::plugin::PluginHost;
using musicd::plugin::PluginHostModule;
using musicd::plugin::PluginHostOptions;
using musicd::plugin::PluginModuleContext;
using musicd::plugin::take_byte_reader;
using musicd::plugin::take_byte_writer;

class TempTree {
public:
  TempTree() {
    static std::atomic<int> counter{0};
    path_ = fs::temp_directory_path() /
            ("musicd_byte_io_test_" + std::to_string(::getpid()) + "_" +
             std::to_string(counter.fetch_add(1)));
    std::error_code ec;
    fs::remove_all(path_, ec);
    fs::create_directories(path_, ec);
  }

  ~TempTree() {
    std::error_code ec;
    fs::remove_all(path_, ec);
  }

  TempTree(const TempTree &) = delete;
  TempTree &operator=(const TempTree &) = delete;

  const fs::path &path() const { return path_; }

  void write(const fs::path &relative, const std::string &content) const {
    const fs::path target = path_ / relative;
    std::error_code ec;
    fs::create_directories(target.parent_path(), ec);
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.close();
    if (!out) {
      throw std::runtime_error("无法写入测试文件: " + target.string());
    }
  }

  void add_plugin(const std::string &directory, const std::string &id,
                  const std::string &body) const {
    write(fs::path(directory) / "manifest.json",
          R"({"id": ")" + id + R"(", "entry": "main.lua"})");
    write(fs::path(directory) / "main.lua",
          "function setup(host, settings)\n" + body + "\nend\n");
  }

private:
  fs::path path_;
};

PluginHostOptions options_for(
    const TempTree &tree,
    std::vector<std::shared_ptr<PluginHostModule>> modules = {}) {
  PluginHostOptions options;
  options.plugins_dir = tree.path();
  options.modules = std::move(modules);
  return options;
}

// 提供宿主 C++ 侧回调，用于验证 Lua 句柄能通过 take_byte_reader/writer
// 取回到 C++，同时保留原始能力。
class CaptureModule final : public PluginHostModule {
public:
  struct PluginState {
    mutable std::mutex mutex;
    std::unique_ptr<IByteReader> reader;
    std::unique_ptr<IByteWriter> writer;
    std::string reader_error;
    std::string writer_error;
  };

  Status install(const PluginModuleContext &ctx) override {
    auto state = std::make_shared<PluginState>();
    {
      std::lock_guard<std::mutex> lock(mutex_);
      states_[ctx.plugin_id] = state;
    }
    lua_State *L = ctx.lua.lua_state();
    sol::table host = ctx.host_table;
    add_capture(L, host, state.get(), "capture_reader",
                &CaptureModule::capture_reader);
    add_capture(L, host, state.get(), "capture_writer",
                &CaptureModule::capture_writer);
    return Status::success();
  }

  Status commit(const PluginModuleContext &) override {
    return Status::success();
  }
  void discard(const PluginModuleContext &) noexcept override {}
  void close() noexcept override {}

  std::shared_ptr<PluginState> state_for(const std::string &plugin_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = states_.find(plugin_id);
    return it == states_.end() ? nullptr : it->second;
  }

private:
  static void add_capture(lua_State *L, sol::table &host, PluginState *state,
                          const char *name, lua_CFunction fn) {
    sol::stack::push(L, sol::make_closure(fn, static_cast<void *>(state)));
    host[name] = sol::stack::pop<sol::object>(L);
  }

  static PluginState *state_of(lua_State *L) {
    return static_cast<PluginState *>(
        sol::stack::get<void *>(L, lua_upvalueindex(1)));
  }

  static int capture_reader(lua_State *L) {
    PluginState *state = state_of(L);
    sol::state_view view(L);
    sol::object handle = sol::stack::get<sol::object>(L, 1);
    auto result = take_byte_reader(handle);
    std::lock_guard<std::mutex> lock(state->mutex);
    if (result.ok()) {
      state->reader = std::move(result).value();
    } else {
      state->reader_error = std::string(error_code_name(result.error().code));
    }
    return 0;
  }

  static int capture_writer(lua_State *L) {
    PluginState *state = state_of(L);
    sol::state_view view(L);
    sol::object handle = sol::stack::get<sol::object>(L, 1);
    auto result = take_byte_writer(handle);
    std::lock_guard<std::mutex> lock(state->mutex);
    if (result.ok()) {
      state->writer = std::move(result).value();
    } else {
      state->writer_error = std::string(error_code_name(result.error().code));
    }
    return 0;
  }

  std::mutex mutex_;
  std::map<std::string, std::shared_ptr<PluginState>> states_;
};

void expect_load_ok(PluginHost &host, LoadResult *out = nullptr) {
  auto loaded = host.load_all();
  ASSERT_TRUE(loaded.ok()) << (loaded.ok() ? "" : loaded.error().message);
  ASSERT_TRUE(loaded.value().errors.empty())
      << (loaded.value().errors.empty() ? "" : loaded.value().errors.front());
  if (out != nullptr) {
    *out = std::move(loaded).value();
  }
}

// ---------------------------------------------------------------------------
// 本机最小 HTTP 服务：支持自定义路由行为，给 open_stream 测试真实 socket。
// ---------------------------------------------------------------------------

struct HttpRequest {
  std::string method;
  std::string path;
  std::map<std::string, std::string> headers;
};

class LocalHttpServer {
public:
  using Handler = std::function<void(const HttpRequest &, int fd)>;

  explicit LocalHttpServer(Handler handler) : handler_(std::move(handler)) {
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) {
      throw std::runtime_error("socket failed");
    }
    int yes = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(listen_fd_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) !=
            0 ||
        ::listen(listen_fd_, 16) != 0) {
      ::close(listen_fd_);
      throw std::runtime_error("bind/listen failed");
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(listen_fd_, reinterpret_cast<sockaddr *>(&addr), &len) !=
        0) {
      ::close(listen_fd_);
      throw std::runtime_error("getsockname failed");
    }
    port_ = ntohs(addr.sin_port);
    thread_ = std::thread([this]() { run(); });
  }

  ~LocalHttpServer() { stop(); }

  LocalHttpServer(const LocalHttpServer &) = delete;
  LocalHttpServer &operator=(const LocalHttpServer &) = delete;

  int port() const { return port_; }

  void stop() {
    if (stopped_.exchange(true)) {
      return;
    }
    ::shutdown(listen_fd_, SHUT_RDWR);
    ::close(listen_fd_);
    listen_fd_ = -1;
    if (thread_.joinable()) {
      thread_.join();
    }
  }

private:
  void run() {
    while (!stopped_.load()) {
      const int fd = ::accept(listen_fd_, nullptr, nullptr);
      if (fd < 0) {
        if (stopped_.load()) {
          return;
        }
        continue;
      }
      HttpRequest request;
      std::string raw;
      char buffer[4096];
      while (raw.find("\r\n\r\n") == std::string::npos) {
        const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
        if (n <= 0) {
          break;
        }
        raw.append(buffer, static_cast<std::size_t>(n));
        if (raw.size() > 64 * 1024) {
          break;
        }
      }
      parse_request(raw, request);
      try {
        handler_(request, fd);
      } catch (...) {
      }
      ::close(fd);
    }
  }

  static void parse_request(const std::string &raw, HttpRequest &out) {
    const std::size_t line_end = raw.find("\r\n");
    if (line_end == std::string::npos) {
      return;
    }
    const std::string line = raw.substr(0, line_end);
    const std::size_t first = line.find(' ');
    const std::size_t second =
        first == std::string::npos ? std::string::npos : line.find(' ', first + 1);
    if (first == std::string::npos || second == std::string::npos) {
      return;
    }
    out.method = line.substr(0, first);
    out.path = line.substr(first + 1, second - first - 1);
    std::size_t pos = line_end + 2;
    while (pos < raw.size()) {
      const std::size_t end = raw.find("\r\n", pos);
      if (end == std::string::npos || end == pos) {
        break;
      }
      const std::string header = raw.substr(pos, end - pos);
      const std::size_t colon = header.find(':');
      if (colon != std::string::npos) {
        std::string key = header.substr(0, colon);
        for (char &c : key) {
          c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        std::size_t value_begin = colon + 1;
        while (value_begin < header.size() && header[value_begin] == ' ') {
          ++value_begin;
        }
        out.headers[key] = header.substr(value_begin);
      }
      pos = end + 2;
    }
  }

  Handler handler_;
  int listen_fd_ = -1;
  int port_ = 0;
  std::atomic<bool> stopped_{false};
  std::thread thread_;
};

void send_all(int fd, const std::string &raw) {
  std::size_t sent = 0;
  while (sent < raw.size()) {
    const ssize_t n =
        ::send(fd, raw.data() + sent, raw.size() - sent, MSG_NOSIGNAL);
    if (n <= 0) {
      return;
    }
    sent += static_cast<std::size_t>(n);
  }
}

std::string response_bytes(int status, const std::string &reason,
                           const std::vector<std::pair<std::string, std::string>> &headers,
                           const std::string &body) {
  std::string out = "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\n";
  for (const auto &[key, value] : headers) {
    out += key + ": " + value + "\r\n";
  }
  out += "Connection: close\r\n\r\n";
  out += body;
  return out;
}

// ---------------------------------------------------------------------------
// 核心字节对象测试
// ---------------------------------------------------------------------------

TEST(PluginByteIoTest, MemoryReaderSupportsReadSeekMetadataAndClose) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
local r, err = host.bytes.reader("abcdef")
assert(r ~= nil and err == nil)

local info = r:info()
assert(info.mime_type == "")
assert(info.size_bytes == 6)
assert(info.seekable == true)
assert(info.etag == nil)
assert(r:prepare() == true)

local a, e = r:read(2):await()
assert(a == "ab" and e == nil)

assert(r:seek(4) == true)
local b, e2 = r:read(10):await()
assert(b == "ef" and e2 == nil)
local c, e3 = r:read(10):await()
assert(c == "" and e3 == nil)

-- 允许 seek 超过末尾，后续读为 EOF。
assert(r:seek(100) == true)
local d, e4 = r:read(1):await()
assert(d == "" and e4 == nil)

-- 非法参数和边界。
local bad, berr = r:read(0)
assert(bad == nil and berr.code == "invalid_request" and berr.retryable == false)
local bad2, berr2 = r:read(1048577)
assert(bad2 == nil and berr2.code == "invalid_request")
local bad3, berr3 = r:seek(-1)
assert(bad3 == nil and berr3.code == "invalid_request")

-- close 幂等，关闭后 info 仍返回快照。
assert(r:close() == true)
assert(r:close() == true)
local closed, cerr = r:read(1)
assert(closed == nil and cerr.code == "cancelled")
local i2 = r:info()
assert(i2.size_bytes == 6 and i2.seekable == true)

-- 无参/nil 为空 reader；非字符串参数报 invalid_request。
local empty = host.bytes.reader()
assert(empty:read(4):await() == "")
local empty2 = host.bytes.reader(nil)
assert(empty2:read(1):await() == "")
local invalid, ierr = host.bytes.reader(123)
assert(invalid == nil and ierr.code == "invalid_request")

-- 二进制内容不截断。
local bin = host.bytes.reader("\0a\255b")
local bin_data = bin:read(4):await()
assert(#bin_data == 4 and bin_data == "\0a\255b")
)");

  PluginHost host(options_for(tree));
  expect_load_ok(host);
  host.close();
}

TEST(PluginByteIoTest, MemoryWriterSupportsAsyncWriteFinishAndErrors) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
local w, err = host.bytes.writer()
assert(w ~= nil and err == nil)
local n, e = w:write("hello"):await()
assert(n == 5 and e == nil)
local n2 = w:write(" world"):await()
assert(n2 == 6)
assert(w:data() == "hello world")

-- 已完成的操作句柄可重复 await，返回同样结果。
local op = w:write("!")
local n1 = op:await()
local n2_repeat = op:await()
assert(n1 == 1 and n2_repeat == 1)
w:data() -- 仅确认可读取快照
assert(w:data() == "hello world!")

assert(w:finish():await() == true)
assert(w:finish():await() == true)
assert(w:data() == "hello world!")

local n3, e3 = w:write("x")
assert(n3 == nil and e3.code == "internal" and e3.retryable == false)
assert(e3.message == "byte io: closed")
local bad, berr = w:write(42)
assert(bad == nil and berr.code == "invalid_request")
)");

  PluginHost host(options_for(tree));
  expect_load_ok(host);
  host.close();
}

TEST(PluginByteIoTest, MemoryOperationsIgnoreCancelBecauseAlreadyReady) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
local r = host.bytes.reader("hello")
local op = r:read(2)
op:cancel()
local value, err = op:await()
assert(value == "he" and err == nil)

local w = host.bytes.writer()
local op2 = w:write("ok")
op2:cancel()
local n, err2 = op2:await()
assert(n == 2 and err2 == nil)
)");

  PluginHost host(options_for(tree));
  expect_load_ok(host);
  host.close();
}

TEST(PluginByteIoTest, TakeTransfersOwnershipAndPreservesCapabilities) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
local r = host.bytes.reader("abc")
assert(host.capture_reader ~= nil)
host.capture_reader(r)
-- 转移后 Lua 句柄失效。
local value, err = r:read(1)
assert(value == nil and err.code == "invalid_request")
local info, ierr = r:info()
assert(info == nil and ierr.code == "invalid_request")

local w = host.bytes.writer()
assert(w:write("xy"):await() == 2)
host.capture_writer(w)
local wn, werr = w:write("z")
assert(wn == nil and werr.code == "invalid_request")
)");

  auto capture = std::make_shared<CaptureModule>();
  PluginHost host(options_for(tree, {capture}));
  expect_load_ok(host);

  auto state = capture->state_for("demo-id");
  ASSERT_NE(state, nullptr);
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    EXPECT_EQ(state->reader_error, "");
    EXPECT_EQ(state->writer_error, "");
    ASSERT_NE(state->reader, nullptr);
    ASSERT_NE(state->writer, nullptr);
  }

  // 取出后的对象保留 IStreamMetadata / ISeekableReader 能力。
  auto *meta = musicd::io::as_stream_metadata(state->reader.get());
  ASSERT_NE(meta, nullptr);
  const auto info = meta->info();
  EXPECT_EQ(info.size_bytes, 3);
  EXPECT_TRUE(info.seekable);

  // 转移后的 reader 不受插件关闭清理影响，仍可直接读取。
  host.close();

  std::vector<std::byte> buffer(4);
  auto read = state->reader->read(
      musicd::io::ByteSpan(buffer.data(), buffer.size()));
  ASSERT_TRUE(read.ok());
  EXPECT_EQ(read.value(), 3u);
  EXPECT_EQ(std::string(reinterpret_cast<const char *>(buffer.data()), 3), "abc");

  auto *seekable = musicd::io::as_seekable(state->reader.get());
  ASSERT_NE(seekable, nullptr);
  EXPECT_TRUE(seekable->seek(1).ok());
  read = state->reader->read(
      musicd::io::ByteSpan(buffer.data(), buffer.size()));
  ASSERT_TRUE(read.ok());
  EXPECT_EQ(read.value(), 2u);

  auto write = state->writer->write(
      musicd::io::ConstByteSpan(reinterpret_cast<const std::byte *>("z"), 1));
  EXPECT_TRUE(write.ok());
  EXPECT_EQ(write.value(), 1u);
  EXPECT_TRUE(state->writer->finish().ok());
}

TEST(PluginByteIoTest, TakeRejectsWrongType) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
host.capture_reader("not-a-handle")
host.capture_writer(123)
)");

  auto capture = std::make_shared<CaptureModule>();
  PluginHost host(options_for(tree, {capture}));
  expect_load_ok(host);
  auto state = capture->state_for("demo-id");
  ASSERT_NE(state, nullptr);
  std::lock_guard<std::mutex> lock(state->mutex);
  EXPECT_EQ(state->reader, nullptr);
  EXPECT_EQ(state->writer, nullptr);
  EXPECT_EQ(state->reader_error, "invalid_request");
  EXPECT_EQ(state->writer_error, "invalid_request");
  host.close();
}

TEST(PluginByteIoTest, TakeRejectsClosedReader) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
local reader = host.bytes.reader("abc")
assert(reader:close() == true)
host.capture_reader(reader)
)");

  auto capture = std::make_shared<CaptureModule>();
  PluginHost host(options_for(tree, {capture}));
  expect_load_ok(host);
  auto state = capture->state_for("demo-id");
  ASSERT_NE(state, nullptr);
  std::lock_guard<std::mutex> lock(state->mutex);
  EXPECT_EQ(state->reader, nullptr);
  EXPECT_EQ(state->reader_error, "invalid_request");
  host.close();
}

// ---------------------------------------------------------------------------
// host.http.open_stream 测试
// ---------------------------------------------------------------------------

LocalHttpServer::Handler make_test_handler() {
  return [](const HttpRequest &request, int fd) {
    if (request.path == "/hello") {
      send_all(fd,
               response_bytes(200, "OK",
                              {{"Content-Type", "audio/mpeg"},
                               {"Content-Length", "5"},
                               {"ETag", "\"tag1\""}},
                              "hello"));
      return;
    }
    if (request.path == "/notfound") {
      send_all(fd, response_bytes(404, "Not Found",
                                  {{"Content-Type", "text/plain"},
                                   {"Content-Length", "4"}},
                                  "nope"));
      return;
    }
    if (request.path == "/range") {
      send_all(fd, response_bytes(206, "Partial Content",
                                  {{"Content-Type", "audio/ogg"},
                                   {"Content-Range", "bytes 0-1/100"},
                                   {"Content-Length", "2"},
                                   {"Content-MD5", "abc"}},
                                  "ab"));
      return;
    }
    if (request.path == "/lastmod") {
      send_all(fd, response_bytes(200, "OK",
                                  {{"Content-Type", "text/plain"},
                                   {"Content-Length", "1"},
                                   {"Last-Modified",
                                    "Wed, 21 Oct 2015 07:28:00 GMT"}},
                                  "x"));
      return;
    }
    if (request.path == "/redirect") {
      send_all(fd, response_bytes(302, "Found",
                                  {{"Location", "/hello"},
                                   {"Content-Length", "0"}},
                                  ""));
      return;
    }
    if (request.path == "/slow") {
      std::this_thread::sleep_for(std::chrono::milliseconds(300));
      send_all(fd, response_bytes(200, "OK",
                                  {{"Content-Length", "1"}}, "x"));
      return;
    }
    if (request.path == "/hold") {
      send_all(fd,
               "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
               "Content-Length: 100\r\nConnection: close\r\n\r\n");
      std::this_thread::sleep_for(std::chrono::milliseconds(400));
      return;
    }
    send_all(fd, response_bytes(404, "Not Found",
                                {{"Content-Length", "0"}}, ""));
  };
}

std::shared_ptr<HttpModule> make_http_module() {
  HttpModule::Options options;
  options.worker_threads = 2;
  options.stream_worker_threads = 2;
  return std::make_shared<HttpModule>(std::move(options));
}

TEST(PluginByteIoHttpTest, OpenStreamValidatesArguments) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
local url = "http://127.0.0.1:1/test"
local a, err = host.http.open_stream{url = url, method = "POST"}
assert(a == nil and err.code == "invalid_request")
local b, err2 = host.http.open_stream{url = url, body = "x"}
assert(b == nil and err2.code == "invalid_request")
local c, err3 = host.http.open_stream{url = url, timeout_ms = 0}
assert(c == nil and err3.code == "invalid_request")
local d, err4 = host.http.open_stream{url = url, headers = {["Bad Header"] = "x"}}
assert(d == nil and err4.code == "invalid_request")
local e, err5 = host.http.open_stream{url = "ftp://127.0.0.1/x"}
assert(e == nil and err5.code == "invalid_request")
)");

  PluginHost host(options_for(tree, {make_http_module()}));
  expect_load_ok(host);
  host.close();
}

TEST(PluginByteIoHttpTest, OpenStreamReturnsReaderMetadataAndSupportsRead) {
  LocalHttpServer server(make_test_handler());
  const std::string base =
      "http://127.0.0.1:" + std::to_string(server.port());

  TempTree tree;
  const std::string script =
      "local url = \"" + base + "/hello\"\n" + R"(
local pending = host.http.open_stream{ url = url }
assert(pending ~= nil)
local res, err = pending:await()
assert(res ~= nil and err == nil)
assert(res.status == 200)
assert(res.final_url == url)
assert(res.headers["content-type"] == "audio/mpeg")
assert(res.metadata.mime_type == "audio/mpeg")
assert(res.metadata.size_bytes == 5)
assert(res.metadata.seekable == false)
assert(res.metadata.etag == 'etag:"tag1"')

local r = res.reader
assert(r ~= nil)
local info = r:info()
assert(info.mime_type == res.metadata.mime_type)
assert(info.size_bytes == res.metadata.size_bytes)
assert(info.seekable == res.metadata.seekable)
assert(info.etag == res.metadata.etag)
assert(r:prepare() == true)

local seek_ok, seek_err = r:seek(0)
assert(seek_ok == nil and seek_err.code == "unsupported")

local a, ae = r:read(2):await()
assert(a == "he" and ae == nil)
local b, be = r:read(10):await()
assert(b == "llo" and be == nil)
local c, ce = r:read(1):await()
assert(c == "" and ce == nil)
local c2 = r:read(1):await()
assert(c2 == "")

-- open_stream 结果一次性取走。
local again, again_err = pending:await()
assert(again == nil and again_err.code == "invalid_request")

assert(r:close() == true)
local closed, closed_err = r:read(1)
assert(closed == nil and closed_err.code == "cancelled")
local snapshot = r:info()
assert(snapshot.size_bytes == 5)
)";
  tree.add_plugin("demo", "demo-id", script);

  PluginHost host(options_for(tree, {make_http_module()}));
  expect_load_ok(host);
  host.close();
}

TEST(PluginByteIoHttpTest, OpenStreamStatusMetadataAndRedirect) {
  LocalHttpServer server(make_test_handler());
  const std::string base =
      "http://127.0.0.1:" + std::to_string(server.port());

  TempTree tree;
  const std::string script =
      "local base = \"" + base + "\"\n" + R"(
local res404 = host.http.open_stream{url = base .. "/notfound"}:await()
assert(res404 ~= nil and res404.status == 404)
assert(res404.metadata.mime_type == "text/plain")
assert(res404.metadata.size_bytes == 4)
assert(res404.reader:read(10):await() == "nope")

local res206 = host.http.open_stream{url = base .. "/range"}:await()
assert(res206 ~= nil and res206.status == 206)
assert(res206.metadata.mime_type == "audio/ogg")
assert(res206.metadata.size_bytes == 100)
assert(res206.metadata.etag == "md5:abc")
assert(res206.reader:read(2):await() == "ab")

local resLM = host.http.open_stream{url = base .. "/lastmod"}:await()
assert(resLM ~= nil and resLM.metadata.etag == "lm:Wed, 21 Oct 2015 07:28:00 GMT")

local redir = host.http.open_stream{url = base .. "/redirect"}:await()
assert(redir ~= nil and redir.status == 200)
assert(redir.final_url == base .. "/hello")
assert(redir.headers["content-type"] == "audio/mpeg")
assert(redir.reader:read(5):await() == "hello")
)";
  tree.add_plugin("demo", "demo-id", script);

  PluginHost host(options_for(tree, {make_http_module()}));
  expect_load_ok(host);
  host.close();
}

TEST(PluginByteIoHttpTest, TakeRejectsReaderWithActiveOperation) {
  LocalHttpServer server(make_test_handler());
  const std::string base =
      "http://127.0.0.1:" + std::to_string(server.port());

  TempTree tree;
  const std::string script =
      "local BASE = \"" + base + "\"\n" + R"(
local held = host.http.open_stream{url = BASE .. "/hold"}:await()
assert(held ~= nil and held.status == 200)
local op = held.reader:read(4)
assert(op ~= nil)
host.capture_reader(held.reader)
)";
  tree.add_plugin("demo", "demo-id", script);

  auto capture = std::make_shared<CaptureModule>();
  PluginHost host(
      options_for(tree, {make_http_module(), capture}));
  expect_load_ok(host);
  auto state = capture->state_for("demo-id");
  ASSERT_NE(state, nullptr);
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    EXPECT_EQ(state->reader, nullptr);
    EXPECT_EQ(state->reader_error, "conflict");
  }
  host.close();
}

TEST(PluginByteIoHttpTest, OpenStreamTimeoutCancelAndCloseInterruptRead) {
  LocalHttpServer server(make_test_handler());
  const std::string base =
      "http://127.0.0.1:" + std::to_string(server.port());

  TempTree tree;
  const std::string script =
      "local BASE = \"" + base + "\"\n" + R"(
function setup(host, settings)
  local slow = host.http.open_stream{url = BASE .. "/slow", timeout_ms = 60}
  local sr, serr = slow:await()
  assert(sr == nil and serr ~= nil and serr.code == "timeout")

  local pending = host.http.open_stream{url = BASE .. "/slow", timeout_ms = 5000}
  pending:cancel()
  local cr, cerr = pending:await()
  assert(cr == nil and cerr ~= nil and cerr.code == "cancelled")

  local held = host.http.open_stream{url = BASE .. "/hold"}:await()
  assert(held ~= nil and held.status == 200)
  local op = held.reader:read(4)
  assert(op ~= nil)
  assert(held.reader:close() == true)
  local data, derr = op:await()
  assert(data == nil and derr ~= nil and derr.code == "cancelled")
end
)";
  tree.add_plugin("demo", "demo-id", script);

  PluginHost host(options_for(tree, {make_http_module()}));
  expect_load_ok(host);
  host.close();
}

} // namespace
