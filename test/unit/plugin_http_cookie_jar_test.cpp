// host.http Cookie Jar 的单元测试。
//
// 第一部分直接验证纯内存 CookieJar 的 Netscape 往返、匹配和原子性；
// 第二部分通过真实 PluginHost 与 FakeTransport 验证多 jar 隔离、默认 jar、
// 持久化、每跳重定向合并、显式 Cookie 优先级与并发请求；
// 第三部分使用本机 POSIX HTTP 服务验证 open_stream 的 Cookie 行为。

#include "net/cookie_jar.h"
#include "plugin/http/http_module.h"
#include "plugin/http/pending_request.h"
#include "plugin/plugin_host.h"
#include "plugin/settings/settings_module.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <gtest/gtest.h>
#include <sol/sol.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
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

using musicd::Status;
using musicd::plugin::HttpModule;
using musicd::plugin::LoadResult;
using musicd::plugin::PluginHost;
using musicd::plugin::PluginHostModule;
using musicd::plugin::PluginHostOptions;
using musicd::plugin::PluginModuleContext;
using musicd::plugin::SettingsModule;

class TempTree {
public:
  TempTree() {
    static std::atomic<int> counter{0};
    path_ = fs::temp_directory_path() /
            ("musicd_plugin_cookie_test_" + std::to_string(::getpid()) + "_" +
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
                  const std::string &body,
                  const std::string &settings = "") const {
    write(fs::path(directory) / "manifest.json",
          R"({"id": ")" + id + R"(", "entry": "main.lua"})");
    if (!settings.empty()) {
      write(fs::path(directory) / "settings.json", settings);
    }
    write(fs::path(directory) / "main.lua",
          "function setup(host, settings)\n" + body + "\nend\n");
  }

private:
  fs::path path_;
};

struct CapturedRequest {
  http_client::Url base;
  std::string method;
  std::string path;
  std::vector<std::string> headers;
  std::string body;
  std::int64_t timeout_ms = 0;
};

struct ScriptedResponse {
  http_client::Response response;
  int delay_ms = 0;
};

http_client::Response make_response(long status, std::string body = "") {
  http_client::Response response;
  response.status = status;
  response.body = std::move(body);
  return response;
}

ScriptedResponse reply(long status, std::string body = "") {
  ScriptedResponse scripted;
  scripted.response = make_response(status, std::move(body));
  return scripted;
}

class FakeState {
public:
  using Responder = std::function<ScriptedResponse(const CapturedRequest &)>;

  void set_responder(Responder responder) {
    std::lock_guard<std::mutex> lock(mutex_);
    responder_ = std::move(responder);
  }

  ScriptedResponse record_and_script(const CapturedRequest &captured) {
    std::lock_guard<std::mutex> lock(mutex_);
    requests.push_back(captured);
    if (responder_) {
      return responder_(captured);
    }
    return reply(200, "ok");
  }

  std::mutex mutex_;
  Responder responder_;
  std::vector<CapturedRequest> requests;
  std::atomic<int> in_flight{0};
  std::atomic<int> max_in_flight{0};
};

class FakeTransport final : public http_client::HttpTransport {
public:
  FakeTransport(http_client::Url base, std::shared_ptr<FakeState> state)
      : base_(std::move(base)), state_(std::move(state)) {}

  http_client::Response request(
      const std::string &method, const std::string &path,
      const std::vector<std::string> &extra_headers, const std::string &body,
      const musicd::CancelHook &cancelled,
      std::int64_t timeout_ms = 0) override {
    CapturedRequest captured;
    captured.base = base_;
    captured.method = method;
    captured.path = path;
    captured.headers = extra_headers;
    captured.body = body;
    captured.timeout_ms = timeout_ms;
    const ScriptedResponse scripted = state_->record_and_script(captured);

    const int current = state_->in_flight.fetch_add(1) + 1;
    int previous_max = state_->max_in_flight.load();
    while (previous_max < current &&
           !state_->max_in_flight.compare_exchange_weak(previous_max, current)) {
    }
    struct Guard {
      std::atomic<int> &counter;
      ~Guard() { counter.fetch_sub(1); }
    } guard{state_->in_flight};

    const auto start = std::chrono::steady_clock::now();
    for (;;) {
      if (cancelled && cancelled()) {
        return scripted.response;
      }
      const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - start)
                               .count();
      if (elapsed >= scripted.delay_ms) {
        return scripted.response;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

private:
  http_client::Url base_;
  std::shared_ptr<FakeState> state_;
};

std::shared_ptr<HttpModule> make_http_module(std::shared_ptr<FakeState> state,
                                             std::size_t worker_threads = 4) {
  HttpModule::Options options;
  options.worker_threads = worker_threads;
  options.max_pending_per_plugin = 32;
  options.transport_factory =
      [state](const http_client::Url &base)
      -> std::unique_ptr<http_client::HttpTransport> {
    return std::make_unique<FakeTransport>(base, state);
  };
  return std::make_shared<HttpModule>(std::move(options));
}

PluginHostOptions options_for(
    const TempTree &tree,
    std::vector<std::shared_ptr<PluginHostModule>> modules) {
  PluginHostOptions options;
  options.plugins_dir = tree.path();
  options.modules = std::move(modules);
  return options;
}

std::string first_error(const LoadResult &result) {
  return result.errors.empty() ? std::string() : result.errors.front();
}

bool has_header_value(const CapturedRequest &request, const std::string &line) {
  return std::find(request.headers.begin(), request.headers.end(), line) !=
         request.headers.end();
}

std::string cookie_header_of(const CapturedRequest &request) {
  for (const std::string &line : request.headers) {
    const std::size_t colon = line.find(':');
    if (colon != std::string::npos) {
      std::string key = line.substr(0, colon);
      for (char &c : key) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      }
      if (key == "cookie") {
        std::size_t begin = colon + 1;
        while (begin < line.size() && line[begin] == ' ') {
          ++begin;
        }
        return line.substr(begin);
      }
    }
  }
  return {};
}

// ---------------------------------------------------------------------------
// 纯内存 CookieJar
// ---------------------------------------------------------------------------

TEST(PluginHttpCookieJarTest, CookieJarMatchingOrderingAndRoundTrip) {
  http_client::CookieJar jar;
  std::string error;
  EXPECT_TRUE(jar.load({}, error));
  std::vector<std::string> lines;
  EXPECT_TRUE(jar.dump(lines, error));
  EXPECT_TRUE(lines.empty());

  const std::string url = "https://example.test/dir/page";
  ASSERT_TRUE(jar.set_cookie(
      url, "sid=abc; Path=/; Domain=example.test; Secure; HttpOnly", error))
      << error;
  EXPECT_TRUE(jar.dump(lines, error));
  ASSERT_EQ(lines.size(), 1u);
  EXPECT_EQ(lines[0],
            "#HttpOnly_.example.test\tTRUE\t/\tTRUE\t0\tsid\tabc");

  ASSERT_TRUE(jar.set_cookie(url, "theme=dark; Path=/dir", error)) << error;
  std::string header;
  EXPECT_TRUE(jar.cookie_header("https://example.test/dir/page", header, error));
  EXPECT_EQ(header, "theme=dark; sid=abc");
  EXPECT_TRUE(jar.cookie_header("http://example.test/dir/page", header, error));
  EXPECT_EQ(header, "theme=dark");
  EXPECT_TRUE(jar.cookie_header("https://other.test/dir/page", header, error));
  EXPECT_EQ(header, "");

  // host-only cookie 不发送到子域。
  EXPECT_TRUE(jar.set_cookie("https://example.test/", "host=only", error));
  EXPECT_TRUE(jar.cookie_header("https://sub.example.test/", header, error));
  EXPECT_EQ(header, "sid=abc");
  EXPECT_EQ(header.find("host=only"), std::string::npos);

  jar.clear();
  ASSERT_TRUE(jar.set_cookie("https://example.test/a/b/c",
                             "root=1; Path=/; Domain=example.test", error));
  ASSERT_TRUE(jar.set_cookie("https://example.test/a/b/c",
                             "leaf=2; Path=/a/b", error));
  ASSERT_TRUE(jar.set_cookie("https://example.test/a/b/c",
                             "mid=3; Path=/a", error));
  EXPECT_TRUE(jar.cookie_header("https://example.test/a/b/c", header, error));
  EXPECT_EQ(header, "leaf=2; mid=3; root=1");
  EXPECT_TRUE(jar.cookie_header("https://example.test/a/bc", header, error));
  EXPECT_EQ(header, "mid=3; root=1");
  EXPECT_TRUE(jar.cookie_header("https://example.test/a", header, error));
  EXPECT_EQ(header, "mid=3; root=1");
  EXPECT_TRUE(jar.cookie_header("https://example.test/ab", header, error));
  EXPECT_EQ(header, "root=1");

  // Domain cookie 匹配子域；Secure 仅 https 发送。
  ASSERT_TRUE(jar.set_cookie("https://example.test/",
                             "sec=4; Path=/; Domain=.example.test; Secure",
                             error));
  EXPECT_TRUE(jar.cookie_header("https://sub.example.test/x", header, error));
  EXPECT_EQ(header, "root=1; sec=4");
  EXPECT_TRUE(jar.cookie_header("http://sub.example.test/x", header, error));
  EXPECT_EQ(header, "root=1");

  // dump/load 无损往返（含 #HttpOnly_、过期时间）。
  ASSERT_TRUE(jar.set_cookie("https://example.test/",
                             "keep=yes; Path=/; Max-Age=3600; HttpOnly",
                             error));
  std::vector<std::string> dumped;
  ASSERT_TRUE(jar.dump(dumped, error));
  EXPECT_EQ(dumped.size(), 5u);
  http_client::CookieJar restored;
  ASSERT_TRUE(restored.load(dumped, error)) << error;
  std::vector<std::string> redumped;
  ASSERT_TRUE(restored.dump(redumped, error));
  EXPECT_EQ(redumped, dumped);

  // load 全量校验，失败不修改已有内容。
  std::vector<std::string> bad_lines = dumped;
  bad_lines.push_back("not a valid cookie line");
  EXPECT_FALSE(jar.load(bad_lines, error));
  std::vector<std::string> after_bad;
  ASSERT_TRUE(jar.dump(after_bad, error));
  EXPECT_EQ(after_bad, dumped);

  // load 合并覆盖相同 (domain,path,name)。
  EXPECT_TRUE(restored.load(
      {"example.test\tFALSE\t/\tFALSE\t0\troot\tchanged"}, error));
  EXPECT_TRUE(restored.cookie_header("https://example.test/a/b/c", header,
                                     error));
  EXPECT_EQ(header, "leaf=2; mid=3; root=changed; sec=4; keep=yes");

  // set_cookie 原子校验：一条非法导致整批不生效。
  EXPECT_FALSE(jar.set_cookie("https://example.test/",
                              "new=1; Path=/\nbroken-without-value", error));
  EXPECT_TRUE(jar.cookie_header("https://example.test/", header, error));
  EXPECT_EQ(header.find("new=1"), std::string::npos);

  // 空行与注释行允许出现在 load 输入中。
  http_client::CookieJar commented;
  EXPECT_TRUE(commented.load({"", "# comment",
                              "example.test\tFALSE\t/\tFALSE\t0\tok\t1"},
                             error));
  EXPECT_TRUE(commented.cookie_header("https://example.test/", header, error));
  EXPECT_EQ(header, "ok=1");

  // Max-Age<=0 与过去 Expires 删除相同键。
  ASSERT_TRUE(jar.set_cookie("https://example.test/",
                             "root=1; Path=/; Domain=example.test; Max-Age=0",
                             error));
  EXPECT_TRUE(jar.cookie_header("https://example.test/a/b/c", header, error));
  EXPECT_EQ(header, "leaf=2; mid=3; sec=4; keep=yes");
  ASSERT_TRUE(jar.set_cookie(
      "https://example.test/",
      "leaf=2; Path=/a/b; Expires=Thu, 01 Jan 1970 00:00:00 GMT", error));
  EXPECT_TRUE(jar.cookie_header("https://example.test/a/b/c", header, error));
  EXPECT_EQ(header, "mid=3; sec=4; keep=yes");

  // absorb 忽略非法行并合并合法行；后写入覆盖前值。
  jar.clear();
  jar.absorb("https://example.test/",
             {"garbage", "one=1; Path=/", "two=2; Path=/a",
              "Set-Cookie: one=updated; Path=/"});
  EXPECT_TRUE(jar.cookie_header("https://example.test/a/x", header, error));
  EXPECT_EQ(header, "two=2; one=updated");

  // 参数/格式错误。
  EXPECT_FALSE(jar.set_cookie("not-a-url", "a=1", error));
  EXPECT_FALSE(jar.set_cookie("https://example.test/", "", error));
  EXPECT_FALSE(jar.set_cookie("https://example.test/",
                              "bad=1; Domain=other.test", error));
  EXPECT_FALSE(jar.cookie_header("bad url", header, error));
}

// ---------------------------------------------------------------------------
// Lua 句柄、默认 jar、持久化、重定向与 FakeTransport 行为
// ---------------------------------------------------------------------------

TEST(PluginHttpCookieJarTest, LuaIsolationPersistenceAndRequests) {
  TempTree tree;
  auto state = std::make_shared<FakeState>();
  state->set_responder([](const CapturedRequest &request) {
    if (request.path == "/redirect") {
      ScriptedResponse out = reply(302);
      out.response.headers["Location"] = "/next";
      out.response.set_cookie.push_back("hop=1; Path=/");
      return out;
    }
    if (request.path == "/next") {
      ScriptedResponse out = reply(302);
      out.response.headers["Location"] = "/final";
      out.response.set_cookie.push_back("hop=2; Path=/; Domain=example.test");
      out.response.set_cookie.push_back("pre=new; Path=/");
      return out;
    }
    if (request.path == "/final") {
      ScriptedResponse out = reply(200, "done");
      out.response.set_cookie.push_back("last=3; Path=/");
      return out;
    }
    return reply(200, "ok");
  });

  tree.add_plugin("p1", "plugin-a", R"LUA(
    local http = host.http
    local base = "https://example.test"
    local j1 = http.new_cookie_jar()
    local j2 = http.new_cookie_jar()
    local dj = http.default_cookie_jar()
    assert(type(j1) == "userdata")
    assert(j1 ~= j2 and j1 ~= dj and j2 ~= dj)

    assert(j1:set_cookie(base .. "/dir/page",
      "sid=abc; Path=/; Domain=example.test; Secure; HttpOnly") == true)
    assert(j2:set_cookie(base .. "/", "sid=other; Path=/") == true)
    assert(dj:set_cookie(base .. "/", "auto=default; Path=/") == true)
    assert(j1:cookie_header(base .. "/dir/page") == "sid=abc")
    assert(j2:cookie_header(base .. "/") == "sid=other")
    assert(dj:cookie_header(base .. "/") == "auto=default")

    local lines = j1:dump()
    assert(type(lines) == "table" and #lines == 1)
    assert(lines[1] ==
      "#HttpOnly_.example.test\tTRUE\t/\tTRUE\t0\tsid\tabc")
    local j3 = http.new_cookie_jar()
    assert(j3:load(lines) == true)
    assert(j3:cookie_header(base .. "/dir/page") == "sid=abc")
    assert(j3:clear() == true)
    assert(j3:cookie_header(base .. "/dir/page") == "")

    -- 用 host.settings 保存/读取 dump 数组，模拟插件自行落盘。
    assert(host.settings.write(dj:dump()) == true)
    local saved = host.settings.read()
    assert(type(saved) == "table" and #saved == 1)
    local restored = http.new_cookie_jar()
    assert(restored:load(saved) == true)
    assert(restored:cookie_header(base .. "/") == "auto=default")

    -- 省略 cookie_jar 使用默认 jar。
    local r0, e0 = http.request{url = base .. "/default"}:await()
    assert(r0 and r0.status == 200 and e0 == nil)
    -- 显式 jar 使用传入状态。
    local r1, e1 = http.request{url = base .. "/explicit", cookie_jar = j2}:await()
    assert(r1 and r1.status == 200 and e1 == nil)
    -- 显式 Cookie 头优先，不从 jar 追加。
    local r2, e2 = http.request{
      url = base .. "/manual",
      cookie_jar = j1,
      headers = {["Cookie"] = "manual=9"},
    }:await()
    assert(r2 and r2.status == 200 and e2 == nil)

    -- 每跳重定向合并 Set-Cookie，并遵循同键后写覆盖。
    assert(dj:set_cookie(base .. "/", "pre=old; Path=/") == true)
    local redir, redir_err = http.request{
      url = base .. "/redirect",
      cookie_jar = dj,
    }:await()
    assert(redir and redir.status == 200 and redir_err == nil)
    assert(redir.final_url == base .. "/final")
    assert(redir.body == "done")
    local after_redir = dj:cookie_header(base .. "/any")
    assert(after_redir:find("pre=new", 1, true), after_redir)
    assert(after_redir:find("hop=2", 1, true), after_redir)
    assert(after_redir:find("last=3", 1, true), after_redir)
    local check, check_err = http.request{
      url = base .. "/check", cookie_jar = dj}:await()
    assert(check and check_err == nil)

    -- 错误语义。
    local v, err = j1:set_cookie("not-a-url", "x=1")
    assert(v == nil and err.code == "invalid_request" and err.retryable == false)
    local lv, lerr = j1:load({"invalid line"})
    assert(lv == nil and lerr.code == "invalid_request")
    assert(j1:cookie_header("https://example.test/dir/page") == "sid=abc")
    local cv, cerr = j1:cookie_header("not-a-url")
    assert(cv == nil and cerr.code == "invalid_request")
    local clv, clerr = j1:clear(123)
    assert(clv == nil and clerr.code == "invalid_request")
    local nv, nerr = http.new_cookie_jar(1)
    assert(nv == nil and nerr.code == "invalid_request")
    local dv, derr = http.default_cookie_jar(1)
    assert(dv == nil and derr.code == "invalid_request")
    local bad_req, bad_err = http.request{
      url = base .. "/x", cookie_jar = {},
    }
    assert(bad_req == nil and bad_err.code == "invalid_request")
    local bad_stream, bad_stream_err = http.open_stream{
      url = base .. "/x", cookie_jar = 42,
    }
    assert(bad_stream == nil and bad_stream_err.code == "invalid_request")
  )LUA");

  tree.add_plugin("p2", "plugin-b", R"LUA(
    local base = "https://example.test"
    local dj = host.http.default_cookie_jar()
    assert(dj:cookie_header(base .. "/") == "")
    assert(dj:set_cookie(base .. "/", "auto=second; Path=/") == true)
    local res, err = host.http.request{url = base .. "/second"}:await()
    assert(res and err == nil)
  )LUA");

  PluginHost host(options_for(
      tree, {make_http_module(state), std::make_shared<SettingsModule>()}));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(result.value().errors.empty()) << first_error(result.value());
  ASSERT_EQ(result.value().plugins.size(), 2u);
  host.close();

  std::map<std::string, std::vector<CapturedRequest>> by_path;
  {
    std::lock_guard<std::mutex> lock(state->mutex_);
    for (const auto &request : state->requests) {
      by_path[request.path].push_back(request);
    }
  }
  ASSERT_EQ(by_path["/default"].size(), 1u);
  EXPECT_EQ(cookie_header_of(by_path["/default"][0]), "auto=default");
  ASSERT_EQ(by_path["/explicit"].size(), 1u);
  EXPECT_EQ(cookie_header_of(by_path["/explicit"][0]), "sid=other");
  ASSERT_EQ(by_path["/manual"].size(), 1u);
  EXPECT_EQ(cookie_header_of(by_path["/manual"][0]), "manual=9");
  EXPECT_EQ(std::find(by_path["/manual"][0].headers.begin(),
                      by_path["/manual"][0].headers.end(),
                      "Cookie: sid=abc"),
            by_path["/manual"][0].headers.end());
  ASSERT_EQ(by_path["/second"].size(), 1u);
  EXPECT_EQ(cookie_header_of(by_path["/second"][0]), "auto=second");

  ASSERT_EQ(by_path["/redirect"].size(), 1u);
  EXPECT_EQ(cookie_header_of(by_path["/redirect"][0]), "auto=default; pre=old");
  ASSERT_EQ(by_path["/next"].size(), 1u);
  EXPECT_EQ(cookie_header_of(by_path["/next"][0]), "auto=default; pre=old; hop=1");
  ASSERT_EQ(by_path["/final"].size(), 1u);
  EXPECT_EQ(cookie_header_of(by_path["/final"][0]), "auto=default; pre=new; hop=2");
  ASSERT_EQ(by_path["/check"].size(), 1u);
  EXPECT_EQ(cookie_header_of(by_path["/check"][0]), "auto=default; pre=new; hop=2; last=3");
}

TEST(PluginHttpCookieJarTest, SameJarConcurrentRequestsRunInParallel) {
  TempTree tree;
  auto state = std::make_shared<FakeState>();
  state->set_responder([](const CapturedRequest &request) {
    ScriptedResponse out = reply(200, request.path);
    out.delay_ms = 120;
    if (request.path == "/slow1") {
      out.response.set_cookie.push_back("one=1; Path=/");
    } else if (request.path == "/slow2") {
      out.response.set_cookie.push_back("two=2; Path=/");
    }
    return out;
  });

  tree.add_plugin("demo", "demo-id", R"LUA(
    local base = "https://example.test"
    local jar = host.http.new_cookie_jar()
    assert(jar:set_cookie(base .. "/", "shared=yes; Path=/") == true)
    local p1 = host.http.request{url = base .. "/slow1", cookie_jar = jar}
    local p2 = host.http.request{url = base .. "/slow2", cookie_jar = jar}
    local r1, e1 = p1:await()
    local r2, e2 = p2:await()
    assert(r1 and r1.status == 200 and e1 == nil)
    assert(r2 and r2.status == 200 and e2 == nil)
    local header = jar:cookie_header(base .. "/")
    assert(header:find("shared=yes", 1, true), header)
    assert(header:find("one=1", 1, true), header)
    assert(header:find("two=2", 1, true), header)
  )LUA");

  PluginHost host(options_for(tree, {make_http_module(state, 4)}));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(result.value().errors.empty()) << first_error(result.value());
  host.close();
  EXPECT_GE(state->max_in_flight.load(), 2);
  std::lock_guard<std::mutex> lock(state->mutex_);
  ASSERT_EQ(state->requests.size(), 2u);
  for (const auto &request : state->requests) {
    EXPECT_EQ(cookie_header_of(request), "shared=yes");
  }
}

// ---------------------------------------------------------------------------
// open_stream 与真实本机 HTTP 服务
// ---------------------------------------------------------------------------

struct LocalHttpRequest {
  std::string method;
  std::string path;
  std::map<std::string, std::string> headers;
};

class LocalHttpServer {
public:
  using Handler =
      std::function<void(const LocalHttpRequest &, int fd)>;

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
      LocalHttpRequest request;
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

  static void parse_request(const std::string &raw, LocalHttpRequest &out) {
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

std::string response_bytes(
    int status, const std::string &reason,
    const std::vector<std::pair<std::string, std::string>> &headers,
    const std::string &body) {
  std::string out =
      "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\n";
  for (const auto &[key, value] : headers) {
    out += key + ": " + value + "\r\n";
  }
  out += "Connection: close\r\n\r\n";
  out += body;
  return out;
}

TEST(PluginHttpCookieJarTest, OpenStreamSendsAbsorbsAndFollowsRedirects) {
  struct Recorded {
    std::string path;
    std::string cookie;
  };
  std::mutex records_mutex;
  std::vector<Recorded> records;

  LocalHttpServer server([&](const LocalHttpRequest &request, int fd) {
    {
      std::lock_guard<std::mutex> lock(records_mutex);
      auto it = request.headers.find("cookie");
      records.push_back(
          {request.path, it == request.headers.end() ? "" : it->second});
    }
    if (request.path == "/start") {
      send_all(fd, response_bytes(
                       302, "Found",
                       {{"Location", "/next"},
                        {"Set-Cookie", "hop=1; Path=/"},
                        {"Content-Length", "0"}},
                       ""));
      return;
    }
    if (request.path == "/next") {
      send_all(fd, response_bytes(
                       200, "OK",
                       {{"Set-Cookie", "last=2; Path=/"},
                        {"Content-Type", "text/plain"},
                        {"Content-Length", "2"}},
                       "ok"));
      return;
    }
    send_all(fd, response_bytes(200, "OK",
                                {{"Content-Type", "text/plain"},
                                 {"Content-Length", "2"}},
                                "ok"));
  });

  const std::string base =
      "http://127.0.0.1:" + std::to_string(server.port());
  TempTree tree;
  const std::string script = "local base = \"" + base + "\"\n" + R"LUA(
    local dj = host.http.default_cookie_jar()
    assert(dj:set_cookie(base .. "/", "pre=0; Path=/") == true)
    local pending = host.http.open_stream{url = base .. "/start"}
    assert(pending ~= nil)
    local res, err = pending:await()
    assert(res ~= nil and err == nil)
    assert(res.status == 200)
    assert(res.final_url == base .. "/next")
    assert(res.headers["content-type"] == "text/plain")
    assert(res.reader:read(10):await() == "ok")
    assert(res.reader:close() == true)

    -- 默认 jar 已吸收最终响应与重定向中间响应的 Set-Cookie。
    local check, check_err =
        host.http.open_stream{url = base .. "/check"}:await()
    assert(check ~= nil and check_err == nil)
    assert(check.reader:read(10):await() == "ok")
    assert(check.reader:close() == true)

    -- 显式 jar 隔离；显式 Cookie 头优先。
    local own = host.http.new_cookie_jar()
    assert(own:set_cookie(base .. "/", "own=7; Path=/") == true)
    local a, ae = host.http.open_stream{
      url = base .. "/own", cookie_jar = own}:await()
    assert(a ~= nil and ae == nil)
    assert(a.reader:read(10):await() == "ok")
    assert(a.reader:close() == true)
    local b, be = host.http.open_stream{
      url = base .. "/manual",
      cookie_jar = own,
      headers = {["Cookie"] = "manual=5"},
    }:await()
    assert(b ~= nil and be == nil)
    assert(b.reader:read(10):await() == "ok")
    assert(b.reader:close() == true)

    local bad, bad_err = host.http.open_stream{
      url = base .. "/bad", cookie_jar = {}}
    assert(bad == nil and bad_err.code == "invalid_request")
  )LUA";
  tree.add_plugin("demo", "demo-id", script);

  HttpModule::Options options;
  options.worker_threads = 2;
  options.stream_worker_threads = 2;
  auto module = std::make_shared<HttpModule>(std::move(options));
  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(result.value().errors.empty()) << first_error(result.value());
  ASSERT_EQ(result.value().plugins.size(), 1u);
  host.close();
  server.stop();

  std::lock_guard<std::mutex> lock(records_mutex);
  std::map<std::string, std::vector<std::string>> by_path;
  for (const auto &record : records) {
    by_path[record.path].push_back(record.cookie);
  }
  ASSERT_EQ(by_path["/start"].size(), 1u);
  EXPECT_EQ(by_path["/start"][0], "pre=0");
  ASSERT_EQ(by_path["/next"].size(), 1u);
  EXPECT_EQ(by_path["/next"][0], "pre=0; hop=1");
  ASSERT_EQ(by_path["/check"].size(), 1u);
  EXPECT_EQ(by_path["/check"][0], "pre=0; hop=1; last=2");
  ASSERT_EQ(by_path["/own"].size(), 1u);
  EXPECT_EQ(by_path["/own"][0], "own=7");
  ASSERT_EQ(by_path["/manual"].size(), 1u);
  EXPECT_EQ(by_path["/manual"][0], "manual=5");
}

} // namespace
