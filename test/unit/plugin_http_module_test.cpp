// host.http 扩展模块的单元测试。
//
// 通过注入 FakeHttpTransport，不访问真实网络；插件树在临时目录中自建，
// 覆盖请求参数、响应规范化、重定向、超时/取消、并发、上限与关闭行为。

#include "plugin/http/http_module.h"
#include "plugin/http/pending_request.h"
#include "plugin/plugin_host.h"

#include <gtest/gtest.h>
#include <sol/sol.hpp>

#include <unistd.h>

#include <algorithm>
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
using musicd::plugin::HttpModule;
using musicd::plugin::LoadResult;
using musicd::plugin::PendingRequest;
using musicd::plugin::PluginHost;
using musicd::plugin::PluginHostModule;
using musicd::plugin::PluginExecutor;
using musicd::plugin::PluginHostOptions;
using musicd::plugin::PluginModuleContext;

class TempTree {
public:
  TempTree() {
    static std::atomic<int> counter{0};
    path_ = fs::temp_directory_path() /
            ("musicd_plugin_http_test_" + std::to_string(::getpid()) + "_" +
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

  void add_source(const std::string &directory, const std::string &id,
                  const std::string &source) const {
    write(fs::path(directory) / "manifest.json",
          R"({"id": ")" + id + R"(", "entry": "main.lua"})");
    write(fs::path(directory) / "main.lua", source);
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
  bool block_until_cancel = false;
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
  std::atomic<int> cancelled{0};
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
        state_->cancelled.fetch_add(1);
        return scripted.response;
      }
      const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - start)
                               .count();
      if (scripted.block_until_cancel) {
        if (timeout_ms > 0 && elapsed >= timeout_ms + 2) {
          return scripted.response;
        }
      } else if (elapsed >= scripted.delay_ms) {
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
                                             std::size_t worker_threads = 4,
                                             std::size_t max_pending = 32) {
  HttpModule::Options options;
  options.worker_threads = worker_threads;
  options.max_pending_per_plugin = max_pending;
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

// 在 close 协程结束、Lua 状态销毁之前读取 close() 写入的全局状态。
class InspectModule final : public PluginHostModule {
public:
  Status install(const PluginModuleContext &) override {
    return Status::success();
  }
  Status commit(const PluginModuleContext &) override {
    return Status::success();
  }
  void discard(const PluginModuleContext &ctx) noexcept override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (ctx.lua.lua_state() == nullptr) {
      close_status = "<null>";
      return;
    }
    const sol::object status = ctx.lua.get<sol::object>("close_status");
    if (status.get_type() == sol::type::string) {
      close_status = status.as<std::string>();
    } else {
      close_status = "<none>";
    }
  }
  void close() noexcept override {}

  std::string close_status = "<unset>";

private:
  std::mutex mutex_;
};

class WeakExecutorModule final : public PluginHostModule {
public:
  Status install(const PluginModuleContext &ctx) override {
    std::lock_guard<std::mutex> lock(mutex_);
    weak_by_id_[ctx.plugin_id] = ctx.executor;
    return Status::success();
  }
  Status commit(const PluginModuleContext &) override {
    return Status::success();
  }
  void discard(const PluginModuleContext &) noexcept override {}
  void close() noexcept override {}

  std::weak_ptr<PluginExecutor> weak_for(const std::string &plugin_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = weak_by_id_.find(plugin_id);
    return it == weak_by_id_.end() ? std::weak_ptr<PluginExecutor>()
                                   : it->second;
  }

private:
  std::mutex mutex_;
  std::map<std::string, std::weak_ptr<PluginExecutor>> weak_by_id_;
};

constexpr const char *kExpectInvalidHelper = R"LUA(
local function expect_invalid(p, err)
  assert(p == nil, "请求句柄应为 nil")
  assert(type(err) == "table", "错误应为表")
  assert(err.code == host.enums.error_code.invalid_request, "错误码应为 invalid_request，实际 " .. tostring(err.code))
  assert(err.retryable == false, "参数错误不应可重试")
  assert(type(err.message) == "string" and err.message ~= "", "缺少错误信息")
end
)LUA";

TEST(PluginHttpModuleTest, GetsResponseAndNormalizesHeaders) {
  TempTree tree;
  auto state = std::make_shared<FakeState>();
  state->set_responder([](const CapturedRequest &) {
    ScriptedResponse scripted = reply(200, R"({"ok":true})");
    scripted.response.headers["Content-Type"] = "application/json";
    scripted.response.headers["X-Custom"] = "last";
    return scripted;
  });
  auto module = make_http_module(state);
  tree.add_plugin("demo", "demo", R"LUA(
    local resp, err = host.http.request{
      url = "https://example.test/api/tracks?limit=2",
      headers = { ["Accept"] = "application/json", ["X-Token"] = "abc" },
      timeout_ms = 1500,
    }:await()
    assert(err == nil, "不应返回错误")
    assert(resp ~= nil, "应返回响应")
    assert(resp.status == 200)
    assert(resp.body == '{"ok":true}')
    assert(resp.final_url == "https://example.test/api/tracks?limit=2")
    assert(resp.headers["content-type"] == "application/json")
    assert(resp.headers["x-custom"] == "last")
    assert(resp.headers["Content-Type"] == nil, "响应头 key 应小写")
  )LUA");

  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(result.value().errors.empty()) << first_error(result.value());
  ASSERT_EQ(result.value().plugins.size(), 1u);

  host.close();
  ASSERT_EQ(state->requests.size(), 1u);
  const CapturedRequest &captured = state->requests[0];
  EXPECT_TRUE(captured.base.https);
  EXPECT_EQ(captured.base.host, "example.test");
  EXPECT_EQ(captured.method, "GET");
  EXPECT_EQ(captured.path, "/api/tracks?limit=2");
  EXPECT_EQ(captured.body, "");
  EXPECT_GT(captured.timeout_ms, 1400);
  EXPECT_LE(captured.timeout_ms, 1500);
  auto has_header = [&](const std::string &line) {
    return std::find(captured.headers.begin(), captured.headers.end(), line) !=
           captured.headers.end();
  };
  EXPECT_TRUE(has_header("Accept: application/json"));
  EXPECT_TRUE(has_header("X-Token: abc"));
}

TEST(PluginHttpModuleTest, PostsBodyAndReturnsNon2xxNormally) {
  TempTree tree;
  auto state = std::make_shared<FakeState>();
  state->set_responder([](const CapturedRequest &request) {
    if (request.method == "POST") {
      return reply(201, "created");
    }
    return reply(404, "missing");
  });
  auto module = make_http_module(state);
  tree.add_plugin("demo", "demo", R"LUA(
    local resp, err = host.http.request{
      method = "POST",
      url = "https://example.test/items",
      headers = { ["Content-Type"] = "text/plain" },
      body = "payload",
    }:await()
    assert(err == nil)
    assert(resp.status == 201 and resp.body == "created")

    local not_found, err2 = host.http.request{
      url = "https://example.test/missing",
    }:await()
    assert(err2 == nil, "非 2xx 不应作为错误")
    assert(not_found.status == 404 and not_found.body == "missing")
  )LUA");

  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(result.value().errors.empty()) << first_error(result.value());
  host.close();

  ASSERT_EQ(state->requests.size(), 2u);
  EXPECT_EQ(state->requests[0].method, "POST");
  EXPECT_EQ(state->requests[0].body, "payload");
  EXPECT_EQ(state->requests[0].headers,
            std::vector<std::string>{"Content-Type: text/plain"});
  EXPECT_EQ(state->requests[1].method, "GET");
  EXPECT_EQ(state->requests[1].path, "/missing");
}

TEST(PluginHttpModuleTest, Redirect302TurnsPostIntoGetAndDropsBody) {
  TempTree tree;
  auto state = std::make_shared<FakeState>();
  state->set_responder([](const CapturedRequest &request) {
    if (request.path == "/submit") {
      ScriptedResponse scripted = reply(302);
      scripted.response.headers["Location"] = "/result?x=1";
      return scripted;
    }
    return reply(200, "done");
  });
  auto module = make_http_module(state);
  tree.add_plugin("demo", "demo", R"LUA(
    local resp, err = host.http.request{
      method = "POST",
      url = "https://example.test/submit",
      body = "payload",
    }:await()
    assert(err == nil)
    assert(resp.status == 200 and resp.body == "done")
    assert(resp.final_url == "https://example.test/result?x=1")
  )LUA");

  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(result.value().errors.empty()) << first_error(result.value());
  host.close();

  ASSERT_EQ(state->requests.size(), 2u);
  EXPECT_EQ(state->requests[0].method, "POST");
  EXPECT_EQ(state->requests[0].body, "payload");
  EXPECT_EQ(state->requests[1].method, "GET");
  EXPECT_EQ(state->requests[1].path, "/result?x=1");
  EXPECT_EQ(state->requests[1].body, "");
}

TEST(PluginHttpModuleTest, Redirect307PreservesMethodAndBodyAcrossProtocolRelativeHost) {
  TempTree tree;
  auto state = std::make_shared<FakeState>();
  state->set_responder([](const CapturedRequest &request) {
    if (request.base.host == "example.test") {
      ScriptedResponse scripted = reply(307);
      scripted.response.headers["Location"] = "//other.test/v2/items";
      return scripted;
    }
    return reply(200, "moved");
  });
  auto module = make_http_module(state);
  tree.add_plugin("demo", "demo", R"LUA(
    local resp, err = host.http.request{
      method = "POST",
      url = "https://example.test/v1/items",
      body = "payload",
    }:await()
    assert(err == nil)
    assert(resp.status == 200 and resp.body == "moved")
    assert(resp.final_url == "https://other.test/v2/items")
  )LUA");

  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(result.value().errors.empty()) << first_error(result.value());
  host.close();

  ASSERT_EQ(state->requests.size(), 2u);
  EXPECT_EQ(state->requests[1].base.host, "other.test");
  EXPECT_EQ(state->requests[1].path, "/v2/items");
  EXPECT_EQ(state->requests[1].method, "POST");
  EXPECT_EQ(state->requests[1].body, "payload");
}

TEST(PluginHttpModuleTest, Redirect303TurnsPostIntoGet) {
  TempTree tree;
  auto state = std::make_shared<FakeState>();
  state->set_responder([](const CapturedRequest &request) {
    if (request.base.host == "example.test") {
      ScriptedResponse scripted = reply(303);
      scripted.response.headers["Location"] = "https://cdn.test/result";
      return scripted;
    }
    return reply(200, "see-other");
  });
  auto module = make_http_module(state);
  tree.add_plugin("demo", "demo", R"LUA(
    local resp, err = host.http.request{
      method = "POST",
      url = "https://example.test/submit",
      body = "payload",
    }:await()
    assert(err == nil)
    assert(resp.status == 200 and resp.body == "see-other")
  )LUA");

  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(result.value().errors.empty()) << first_error(result.value());
  host.close();

  ASSERT_EQ(state->requests.size(), 2u);
  EXPECT_EQ(state->requests[1].method, "GET");
  EXPECT_EQ(state->requests[1].body, "");
}

TEST(PluginHttpModuleTest, FollowsFiveRedirectsAndReturnsFinalUrl) {
  TempTree tree;
  auto state = std::make_shared<FakeState>();
  state->set_responder([](const CapturedRequest &request) {
    if (request.path == "/r5") {
      return reply(200, "end");
    }
    const int index = request.path.size() == 3
                          ? request.path[2] - '0'
                          : 0;
    ScriptedResponse scripted = reply(302);
    scripted.response.headers["Location"] =
        "/r" + std::to_string(index + 1);
    return scripted;
  });
  auto module = make_http_module(state);
  tree.add_plugin("demo", "demo", R"LUA(
    local resp, err = host.http.request{
      url = "https://example.test/r0",
    }:await()
    assert(err == nil)
    assert(resp.status == 200 and resp.body == "end")
    assert(resp.final_url == "https://example.test/r5")
  )LUA");

  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(result.value().errors.empty()) << first_error(result.value());
  host.close();

  EXPECT_EQ(state->requests.size(), 6u);
}

TEST(PluginHttpModuleTest, RejectsSixthRedirect) {
  TempTree tree;
  auto state = std::make_shared<FakeState>();
  state->set_responder([](const CapturedRequest &) {
    ScriptedResponse scripted = reply(302);
    scripted.response.headers["Location"] = "/loop";
    return scripted;
  });
  auto module = make_http_module(state);
  tree.add_plugin("demo", "demo", R"LUA(
    local resp, err = host.http.request{
      url = "https://example.test/loop",
    }:await()
    assert(resp == nil)
    assert(err.code == host.enums.error_code.provider_unavailable)
    assert(err.retryable == false)
  )LUA");

  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(result.value().errors.empty()) << first_error(result.value());
  host.close();

  EXPECT_EQ(state->requests.size(), 6u);
}

TEST(PluginHttpModuleTest, RejectsNonHttpRedirectScheme) {
  TempTree tree;
  auto state = std::make_shared<FakeState>();
  state->set_responder([](const CapturedRequest &) {
    ScriptedResponse scripted = reply(302);
    scripted.response.headers["Location"] = "ftp://example.test/file";
    return scripted;
  });
  auto module = make_http_module(state);
  tree.add_plugin("demo", "demo", R"LUA(
    local resp, err = host.http.request{
      url = "https://example.test/",
    }:await()
    assert(resp == nil)
    assert(err.code == host.enums.error_code.provider_unavailable)
    assert(err.retryable == false)
  )LUA");

  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(result.value().errors.empty()) << first_error(result.value());
  host.close();

  EXPECT_EQ(state->requests.size(), 1u);
}

TEST(PluginHttpModuleTest, RedirectWithoutLocationIsReturnedAsResponse) {
  TempTree tree;
  auto state = std::make_shared<FakeState>();
  state->set_responder([](const CapturedRequest &) { return reply(302, "no-loc"); });
  auto module = make_http_module(state);
  tree.add_plugin("demo", "demo", R"LUA(
    local resp, err = host.http.request{
      url = "https://example.test/redirect",
    }:await()
    assert(err == nil)
    assert(resp.status == 302 and resp.body == "no-loc")
    assert(resp.final_url == "https://example.test/redirect")
  )LUA");

  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(result.value().errors.empty()) << first_error(result.value());
  host.close();
  EXPECT_EQ(state->requests.size(), 1u);
}

TEST(PluginHttpModuleTest, NetworkFailureIsRetryableProviderUnavailable) {
  TempTree tree;
  auto state = std::make_shared<FakeState>();
  state->set_responder([](const CapturedRequest &) { return reply(0); });
  auto module = make_http_module(state);
  tree.add_plugin("demo", "demo", R"LUA(
    local resp, err = host.http.request{
      url = "https://example.test/fail",
    }:await()
    assert(resp == nil)
    assert(err.code == host.enums.error_code.provider_unavailable)
    assert(err.retryable == true)
  )LUA");

  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(result.value().errors.empty()) << first_error(result.value());
  host.close();
}

TEST(PluginHttpModuleTest, MapsTransportErrorsToPluginErrors) {
  TempTree tree;
  auto state = std::make_shared<FakeState>();
  state->set_responder([](const CapturedRequest &request) {
    http_client::Response response;
    response.status = 0;
    if (request.path == "/timeout") {
      response.transport_error = http_client::TransportError::Timeout;
    } else if (request.path == "/cancelled") {
      response.transport_error = http_client::TransportError::Cancelled;
    } else if (request.path == "/dns") {
      response.transport_error = http_client::TransportError::Dns;
    } else if (request.path == "/connect") {
      response.transport_error = http_client::TransportError::Connect;
    } else if (request.path == "/tls") {
      response.transport_error = http_client::TransportError::Tls;
    } else {
      response.transport_error = http_client::TransportError::Other;
    }
    return ScriptedResponse{std::move(response), 0, false};
  });
  auto module = make_http_module(state);
  tree.add_plugin("demo", "demo", R"LUA(
    local function expect(path, code, retryable)
      local resp, err = host.http.request{
        url = "https://example.test" .. path,
      }:await()
      assert(resp == nil, path .. " 不应成功")
      assert(type(err) == "table", path .. " 缺少错误表")
      assert(err.code == code,
             path .. " 错误码应为 " .. code .. "，实际 " .. tostring(err.code))
      assert(err.retryable == retryable,
             path .. " retryable 应为 " .. tostring(retryable))
    end
    expect("/timeout", host.enums.error_code.timeout, true)
    expect("/cancelled", host.enums.error_code.cancelled, false)
    expect("/dns", host.enums.error_code.provider_unavailable, true)
    expect("/connect", host.enums.error_code.provider_unavailable, true)
    expect("/tls", host.enums.error_code.provider_unavailable, true)
    expect("/other", host.enums.error_code.provider_unavailable, true)
  )LUA");

  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(result.value().errors.empty()) << first_error(result.value());
  host.close();
  EXPECT_EQ(state->requests.size(), 6u);
}

TEST(PluginHttpModuleTest, TimesOutAndReportsTimeout) {
  TempTree tree;
  auto state = std::make_shared<FakeState>();
  state->set_responder([](const CapturedRequest &) {
    ScriptedResponse scripted = reply(0);
    scripted.block_until_cancel = true;
    return scripted;
  });
  auto module = make_http_module(state);
  tree.add_plugin("demo", "demo", R"LUA(
    local resp, err = host.http.request{
      url = "https://example.test/slow",
      timeout_ms = 30,
    }:await()
    assert(resp == nil)
    assert(err.code == host.enums.error_code.timeout)
    assert(err.retryable == true)
  )LUA");

  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(result.value().errors.empty()) << first_error(result.value());
  host.close();

  ASSERT_EQ(state->requests.size(), 1u);
  EXPECT_GT(state->requests[0].timeout_ms, 0);
  EXPECT_LE(state->requests[0].timeout_ms, 30);
}

TEST(PluginHttpModuleTest, CancelReturnsCancelledError) {
  TempTree tree;
  auto state = std::make_shared<FakeState>();
  state->set_responder([](const CapturedRequest &) {
    ScriptedResponse scripted = reply(0);
    scripted.block_until_cancel = true;
    return scripted;
  });
  auto module = make_http_module(state);
  tree.add_plugin("demo", "demo", R"LUA(
    local p = host.http.request{ url = "https://example.test/slow" }
    assert(p ~= nil)
    p:cancel()
    local resp, err = p:await()
    assert(resp == nil)
    assert(err.code == host.enums.error_code.cancelled)
    assert(err.retryable == false)
  )LUA");

  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(result.value().errors.empty()) << first_error(result.value());
  host.close();
}

TEST(PluginHttpModuleTest, CompletedRequestCanBeAwaitedAgain) {
  TempTree tree;
  auto state = std::make_shared<FakeState>();
  state->set_responder([](const CapturedRequest &) { return reply(200, "body"); });
  auto module = make_http_module(state);
  tree.add_plugin("demo", "demo", R"LUA(
    local p = host.http.request{ url = "https://example.test/once" }
    local r1, e1 = p:await()
    assert(e1 == nil and r1.status == 200 and r1.body == "body")
    local r2, e2 = p:await()
    assert(e2 == nil and r2.status == 200 and r2.body == "body")
  )LUA");

  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(result.value().errors.empty()) << first_error(result.value());
  host.close();
  EXPECT_EQ(state->requests.size(), 1u);
}

TEST(PluginHttpModuleTest, PendingRequestOnlyAllowsOneAwaiter) {
  auto pending = std::make_shared<PendingRequest>(nullptr, nullptr);
  EXPECT_TRUE(pending->mark_awaiting());
  EXPECT_FALSE(pending->mark_awaiting());
  pending->clear_awaiting();
  EXPECT_TRUE(pending->mark_awaiting());
  pending->cancel();
  EXPECT_TRUE(pending->is_cancelled());
  EXPECT_TRUE(pending->ready());
}

TEST(PluginHttpModuleTest, ConcurrentRequestsAwaitOutOfOrder) {
  TempTree tree;
  auto state = std::make_shared<FakeState>();
  state->set_responder([](const CapturedRequest &request) {
    ScriptedResponse scripted;
    if (request.path == "/slow") {
      scripted = reply(200, "slow");
      scripted.delay_ms = 60;
    } else {
      scripted = reply(200, "fast");
      scripted.delay_ms = 10;
    }
    return scripted;
  });
  auto module = make_http_module(state);
  tree.add_plugin("demo", "demo", R"LUA(
    local p1 = host.http.request{ url = "https://example.test/slow" }
    local p2 = host.http.request{ url = "https://example.test/fast" }
    local r2, e2 = p2:await()
    assert(e2 == nil and r2.body == "fast")
    local r1, e1 = p1:await()
    assert(e1 == nil and r1.body == "slow")
  )LUA");

  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(result.value().errors.empty()) << first_error(result.value());
  host.close();

  EXPECT_EQ(state->requests.size(), 2u);
  EXPECT_GE(state->max_in_flight.load(), 2);
}

TEST(PluginHttpModuleTest, SetupReturnCancelsUnawaitedRequests) {
  TempTree tree;
  auto state = std::make_shared<FakeState>();
  state->set_responder([](const CapturedRequest &) {
    ScriptedResponse scripted = reply(0);
    scripted.block_until_cancel = true;
    return scripted;
  });
  auto module = make_http_module(state);
  auto inspect = std::make_shared<InspectModule>();
  tree.add_source("demo", "demo", R"LUA(
function setup(host, settings)
  saved_host = host
  saved = host.http.request{ url = "https://example.test/background" }
  assert(saved ~= nil)
end

function close()
  local resp, err = saved:await()
  if resp == nil and err ~= nil and err.code == saved_host.enums.error_code.cancelled then
    close_status = "ok"
  else
    close_status = "unexpected"
  end
end
)LUA");

  PluginHost host(options_for(tree, {module, inspect}));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(result.value().errors.empty()) << first_error(result.value());
  host.close();

  EXPECT_EQ(inspect->close_status, "ok");
}

TEST(PluginHttpModuleTest, PendingRequestLimitReturnsRateLimited) {
  TempTree tree;
  auto state = std::make_shared<FakeState>();
  state->set_responder([](const CapturedRequest &) {
    ScriptedResponse scripted = reply(0);
    scripted.block_until_cancel = true;
    return scripted;
  });
  auto module = make_http_module(state, 4, 3);
  tree.add_plugin("demo", "demo", R"LUA(
    local ps = {}
    for i = 1, 3 do
      local p, err = host.http.request{ url = "https://example.test/p" .. i }
      assert(p ~= nil and err == nil)
      ps[#ps + 1] = p
    end
    local p4, err4 = host.http.request{ url = "https://example.test/p4" }
    assert(p4 == nil)
    assert(err4.code == host.enums.error_code.rate_limited)
    assert(err4.retryable == true)
  )LUA");

  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(result.value().errors.empty()) << first_error(result.value());
  host.close();
  EXPECT_LE(state->requests.size(), 3u);
}

TEST(PluginHttpModuleTest, RejectsInvalidArguments) {
  TempTree tree;
  auto state = std::make_shared<FakeState>();
  auto module = make_http_module(state);
  tree.add_plugin("demo", "demo",
                  std::string(kExpectInvalidHelper) + R"LUA(
    expect_invalid(host.http.request())
    expect_invalid(host.http.request{})
    expect_invalid(host.http.request{ url = 123 })
    expect_invalid(host.http.request{ url = "ftp://example.test/" })
    expect_invalid(host.http.request{ url = "https://example.test/a b" })
    expect_invalid(host.http.request{ url = "https:///path" })
    expect_invalid(host.http.request{
      url = "https://example.test/",
      method = "BAD METHOD",
    })
    expect_invalid(host.http.request{
      url = "https://example.test/",
      headers = "x",
    })
    expect_invalid(host.http.request{
      url = "https://example.test/",
      headers = { X = 1 },
    })
    expect_invalid(host.http.request{
      url = "https://example.test/",
      headers = { X = "a\r\nb" },
    })
    expect_invalid(host.http.request{
      url = "https://example.test/",
      body = 123,
    })
    expect_invalid(host.http.request{
      url = "https://example.test/",
      timeout_ms = 0,
    })
    expect_invalid(host.http.request{
      url = "https://example.test/",
      timeout_ms = 1.5,
    })
    expect_invalid(host.http.request{
      url = "https://example.test/",
      timeout_ms = "10",
    })
  )LUA");

  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(result.value().errors.empty()) << first_error(result.value());
  host.close();
  EXPECT_TRUE(state->requests.empty());
}

TEST(PluginHttpModuleTest, ClosePhaseRequestsAreImmediatelyCancelled) {
  TempTree tree;
  auto state = std::make_shared<FakeState>();
  auto module = make_http_module(state);
  auto inspect = std::make_shared<InspectModule>();
  tree.add_source("demo", "demo", R"LUA(
function setup(host, settings)
  saved_host = host
  close_status = "setup"
end

function close()
  local p, err = saved_host.http.request{ url = "https://example.test/close" }
  if p == nil then
    close_status = "request_nil:" .. tostring(err and err.code)
    return
  end
  local resp, await_err = p:await()
  if resp == nil and await_err ~= nil and await_err.code == saved_host.enums.error_code.cancelled then
    close_status = "ok"
  else
    close_status = "unexpected"
  end
end
)LUA");

  PluginHost host(options_for(tree, {module, inspect}));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(result.value().errors.empty()) << first_error(result.value());
  host.close();

  EXPECT_EQ(inspect->close_status, "ok");
  EXPECT_TRUE(state->requests.empty());
}

TEST(PluginHttpModuleTest, AwaitYieldDoesNotLeakRequest) {
  TempTree tree;
  auto state = std::make_shared<FakeState>();
  state->set_responder([](const CapturedRequest &) {
    ScriptedResponse scripted = reply(200, "ok");
    scripted.delay_ms = 100;
    return scripted;
  });
  auto module = make_http_module(state);
  auto weak_module = std::make_shared<WeakExecutorModule>();
  tree.add_plugin("demo", "demo-id", R"LUA(
local response, err = host.http.request{
  url = "https://example.test/slow",
  timeout_ms = 5000,
}:await()
assert(response ~= nil and err == nil and response.body == "ok")
)LUA");

  std::weak_ptr<PluginExecutor> weak_executor;
  bool assigned = false;
  bool loaded_ok = false;
  std::string load_error;
  {
    PluginHost host(options_for(tree, {module, weak_module}));
    auto loaded = host.load_all();
    if (!loaded.ok()) {
      load_error = loaded.error().message;
    } else if (!loaded.value().errors.empty()) {
      load_error = loaded.value().errors.front();
    } else {
      loaded_ok = true;
    }
    weak_executor = weak_module->weak_for("demo-id");
    assigned = true;
    host.close();
  }

  ASSERT_TRUE(loaded_ok) << load_error;
  ASSERT_TRUE(assigned);
  EXPECT_TRUE(weak_executor.expired())
      << "lua_pending_await 在挂起路径泄漏了 PendingRequest/executor";
}


} // namespace
