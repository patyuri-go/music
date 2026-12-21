// 插件 Web 路由扩展模块的单元测试。
//
// 使用真实 PluginHost 在临时插件树中运行 Lua setup，覆盖静态目录注册与
// 安全边界、action 分发/错误信封/请求体限制、注册冲突致命失败，以及
// 独立 action 池的队列上限与取消语义。

#include "plugin/web/web_module.h"

#include "action_pool.h"

#include "core/json_util.h"
#include "core/request_cancel.h"
#include "plugin/plugin_host.h"

#include <gtest/gtest.h>

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

namespace {

namespace fs = std::filesystem;

using musicd::ErrorCode;
using musicd::monotonic_ms;
using musicd::RequestCancel;
using musicd::Status;
using musicd::StopReason;
using musicd::plugin::PluginHost;
using musicd::plugin::PluginHostOptions;
using musicd::plugin::WebModule;
using musicd::plugin::detail::ActionPool;
using musicd::plugin::detail::ActionPoolSubmit;
using musicd::plugin::detail::ActionPoolTask;

class TempTree {
public:
  TempTree() {
    static std::atomic<int> counter{0};
    path_ = fs::temp_directory_path() /
            ("musicd_plugin_web_test_" + std::to_string(::getpid()) + "_" +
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

PluginHostOptions options_for(const TempTree &tree,
                              const std::shared_ptr<WebModule> &web) {
  PluginHostOptions options;
  options.plugins_dir = tree.path();
  options.fail_if_all_failed = false;
  options.modules.push_back(web);
  return options;
}

std::optional<WebModule::HttpResponse> send(WebModule &web, std::string method,
                                            std::string path,
                                            std::string body = {}) {
  auto promise = std::make_shared<std::promise<WebModule::HttpResponse>>();
  auto future = promise->get_future();
  WebModule::HttpRequest request;
  request.method = std::move(method);
  request.path = std::move(path);
  request.body = std::move(body);
  web.handle_http(std::move(request),
                  [promise](WebModule::HttpResponse response) {
                    promise->set_value(std::move(response));
                  });
  if (future.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
    return std::nullopt;
  }
  return future.get();
}

std::optional<Json::Value> parse_body(const WebModule::HttpResponse &response) {
  const auto parsed = ::json_util::parse(response.body);
  if (!parsed) {
    return std::nullopt;
  }
  return *parsed;
}

const char *kEchoPlugin = R"(
    if type(host.register_static) ~= "function" then
      return false, "missing host.register_static"
    end
    if type(host.register_action) ~= "function" then
      return false, "missing host.register_action"
    end
    local ok, err = host.register_static({ dir = "web" })
    if not ok then return false, "static: " .. tostring(err and err.message) end
    local ok2, err2 = host.register_action({
      path = "/echo",
      handler = function(input, ctx)
        if type(ctx.cancelled) ~= "function" then return nil, { code = "internal", message = "no ctx.cancelled" } end
        return { echo = input, cancelled = ctx.cancelled(), deadline = ctx.deadline_ms }
      end,
    })
    if not ok2 then return false, "echo: " .. tostring(err2 and err2.message) end
    local ok3, err3 = host.register_action({
      path = "/fail",
      handler = function(input, ctx) return nil, { code = "not_found", message = "nope" } end,
    })
    if not ok3 then return false, "fail: " .. tostring(err3 and err3.message) end
    local ok4, err4 = host.register_action({
      path = "/boom",
      handler = function(input, ctx) error("boom") end,
    })
    if not ok4 then return false, "boom: " .. tostring(err4 and err4.message) end
    local ok5, err5 = host.register_action({
      path = "/unserializable",
      handler = function(input, ctx) return function() end end,
    })
    if not ok5 then return false, "unserializable: " .. tostring(err5 and err5.message) end
  )";

// 测试用可取消 awaitable：挂起后直到取消或显式完成才就绪。
class WaitAwaitable final : public musicd::plugin::PluginAwaitable {
public:
  bool ready() const noexcept override {
    std::lock_guard<std::mutex> lock(mutex_);
    return ready_;
  }

  int push_results(sol::state_view) override { return 0; }

  void cancel() noexcept override {
    std::lock_guard<std::mutex> lock(mutex_);
    cancelled_ = true;
    ready_ = true;
  }

  bool cancelled() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cancelled_;
  }

private:
  mutable std::mutex mutex_;
  bool ready_ = false;
  bool cancelled_ = false;
};

// 向 host 表注入 await_forever，用于模拟长时间运行、只能被取消的 action。
class WaitModule final : public musicd::plugin::PluginHostModule {
public:
  struct State {
    std::shared_ptr<musicd::plugin::PluginExecutor> executor;
    mutable std::mutex mutex;
    std::condition_variable cv;
    std::vector<std::shared_ptr<WaitAwaitable>> awaitables;
  };

  Status install(const musicd::plugin::PluginModuleContext &ctx) override {
    auto state = std::make_shared<State>();
    state->executor = ctx.executor;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      states_[ctx.plugin_id] = state;
    }
    lua_State *L = ctx.lua.lua_state();
    sol::table host = ctx.host_table;
    sol::stack::push(L, sol::make_closure(&WaitModule::await_forever,
                                          static_cast<void *>(state.get())));
    host["await_forever"] = sol::stack::pop<sol::object>(L);
    return Status::success();
  }

  Status commit(const musicd::plugin::PluginModuleContext &) override {
    return Status::success();
  }

  void discard(const musicd::plugin::PluginModuleContext &) noexcept override {}

  void close() noexcept override {}

  std::shared_ptr<WaitAwaitable> awaitable_for(const std::string &plugin_id,
                                               std::size_t index = 0) {
    std::shared_ptr<State> state;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      const auto it = states_.find(plugin_id);
      if (it == states_.end()) {
        return nullptr;
      }
      state = it->second;
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    return index < state->awaitables.size() ? state->awaitables[index]
                                            : nullptr;
  }

  bool wait_for_awaitable(
      const std::string &plugin_id, std::size_t index = 0,
      std::chrono::milliseconds timeout = std::chrono::seconds(2)) {
    std::shared_ptr<State> state;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      const auto it = states_.find(plugin_id);
      if (it == states_.end()) {
        return false;
      }
      state = it->second;
    }
    std::unique_lock<std::mutex> lock(state->mutex);
    return state->cv.wait_for(
        lock, timeout, [&]() { return state->awaitables.size() > index; });
  }

private:
  static int await_forever(lua_State *L) {
    auto *state =
        static_cast<State *>(sol::stack::get<void *>(L, lua_upvalueindex(1)));
    auto awaitable = std::make_shared<WaitAwaitable>();
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      state->awaitables.push_back(awaitable);
    }
    state->cv.notify_all();
    return state->executor->await(awaitable);
  }

  std::mutex mutex_;
  std::map<std::string, std::shared_ptr<State>> states_;
};

struct LoadedFixture {
  std::shared_ptr<WebModule> web;
  std::unique_ptr<PluginHost> host;
};

LoadedFixture load_plugin(const TempTree &tree, const std::string &body,
                          WebModule::Options options = WebModule::Options{}) {
  LoadedFixture fixture;
  fixture.web = std::make_shared<WebModule>(options);
  tree.add_plugin("demo", "demo-id", body);
  fixture.host = std::make_unique<PluginHost>(options_for(tree, fixture.web));
  return fixture;
}

TEST(PluginWebModuleTest, StaticServingAndBoundaries) {
  TempTree tree;
  tree.write("demo/web/index.html", "<html>hello</html>");
  tree.write("demo/web/style.css", "body{}");
  tree.write("demo/web/.hidden", "secret");
  tree.write("demo/outside.txt", "outside");

  LoadedFixture fixture = load_plugin(tree, kEchoPlugin);
  auto result = fixture.host->load_all();
  ASSERT_TRUE(result.ok()) << result.error().message;
  ASSERT_TRUE(result.value().errors.empty());
  ASSERT_EQ(result.value().plugins.size(), 1u);

  auto index = send(*fixture.web, "GET", "/plugins/demo-id/");
  ASSERT_TRUE(index.has_value());
  EXPECT_EQ(index->status, 200);
  EXPECT_EQ(index->body, "<html>hello</html>");

  auto head = send(*fixture.web, "HEAD", "/plugins/demo-id/");
  ASSERT_TRUE(head.has_value());
  EXPECT_EQ(head->status, 200);
  EXPECT_TRUE(head->body.empty());
  EXPECT_EQ(head->headers.count("Content-Length"), 1u);

  auto css = send(*fixture.web, "GET", "/plugins/demo-id/style.css");
  ASSERT_TRUE(css.has_value());
  EXPECT_EQ(css->status, 200);
  EXPECT_EQ(css->body, "body{}");

  auto missing = send(*fixture.web, "GET", "/plugins/demo-id/nope.txt");
  ASSERT_TRUE(missing.has_value());
  EXPECT_EQ(missing->status, 404);
  auto missing_body = parse_body(*missing);
  ASSERT_TRUE(missing_body.has_value());
  EXPECT_EQ((*missing_body)["error"]["code"].asString(), "not_found");

  auto hidden = send(*fixture.web, "GET", "/plugins/demo-id/.hidden");
  ASSERT_TRUE(hidden.has_value());
  EXPECT_EQ(hidden->status, 404);

  auto traversal =
      send(*fixture.web, "GET", "/plugins/demo-id/../manifest.json");
  ASSERT_TRUE(traversal.has_value());
  EXPECT_EQ(traversal->status, 404);

  std::error_code link_ec;
  fs::create_symlink(tree.path() / "demo" / "outside.txt",
                     tree.path() / "demo" / "web" / "escape.txt", link_ec);
  if (!link_ec) {
    auto symlink = send(*fixture.web, "GET", "/plugins/demo-id/escape.txt");
    ASSERT_TRUE(symlink.has_value());
    EXPECT_EQ(symlink->status, 404);
  }

  auto encoded =
      send(*fixture.web, "GET", "/plugins/demo-id/%2e%2e/outside.txt");
  ASSERT_TRUE(encoded.has_value());
  EXPECT_EQ(encoded->status, 404);

  auto method = send(*fixture.web, "POST", "/plugins/demo-id/");
  ASSERT_TRUE(method.has_value());
  EXPECT_EQ(method->status, 405);
  auto method_body = parse_body(*method);
  ASSERT_TRUE(method_body.has_value());
  EXPECT_EQ((*method_body)["error"]["code"].asString(), "unsupported");

  auto unknown = send(*fixture.web, "GET", "/plugins/nope/");
  ASSERT_TRUE(unknown.has_value());
  EXPECT_EQ(unknown->status, 404);

  fixture.host->close();
}

TEST(PluginWebModuleTest, ActionDispatchAndErrorEnvelopes) {
  TempTree tree;
  tree.write("demo/web/index.html", "<html></html>");
  LoadedFixture fixture = load_plugin(tree, kEchoPlugin);
  auto result = fixture.host->load_all();
  ASSERT_TRUE(result.ok()) << result.error().message;
  ASSERT_TRUE(result.value().errors.empty());

  auto echo =
      send(*fixture.web, "POST", "/plugins/demo-id/api/echo", R"({"a": 1})");
  ASSERT_TRUE(echo.has_value());
  EXPECT_EQ(echo->status, 200);
  auto echo_body = parse_body(*echo);
  ASSERT_TRUE(echo_body.has_value());
  const Json::Value &value = (*echo_body)["value"];
  EXPECT_EQ(value["echo"]["a"].asInt(), 1);
  EXPECT_FALSE(value["cancelled"].asBool());
  EXPECT_TRUE(value["deadline"].isNumeric());

  auto empty = send(*fixture.web, "POST", "/plugins/demo-id/api/echo");
  ASSERT_TRUE(empty.has_value());
  EXPECT_EQ(empty->status, 200);
  auto empty_body = parse_body(*empty);
  ASSERT_TRUE(empty_body.has_value());
  EXPECT_TRUE((*empty_body)["value"]["echo"].isObject());
  EXPECT_TRUE((*empty_body)["value"]["echo"].empty());

  auto wrong_method = send(*fixture.web, "GET", "/plugins/demo-id/api/echo");
  ASSERT_TRUE(wrong_method.has_value());
  EXPECT_EQ(wrong_method->status, 405);

  auto unknown_action = send(*fixture.web, "GET", "/plugins/demo-id/api/nope");
  ASSERT_TRUE(unknown_action.has_value());
  EXPECT_EQ(unknown_action->status, 404);

  auto invalid_json =
      send(*fixture.web, "POST", "/plugins/demo-id/api/echo", "{not json");
  ASSERT_TRUE(invalid_json.has_value());
  EXPECT_EQ(invalid_json->status, 400);
  auto invalid_body = parse_body(*invalid_json);
  ASSERT_TRUE(invalid_body.has_value());
  EXPECT_EQ((*invalid_body)["error"]["code"].asString(), "invalid_request");

  const std::string too_large(1024 * 1024 + 1, 'a');
  auto oversized =
      send(*fixture.web, "POST", "/plugins/demo-id/api/echo", too_large);
  ASSERT_TRUE(oversized.has_value());
  EXPECT_EQ(oversized->status, 400);

  auto failure =
      send(*fixture.web, "POST", "/plugins/demo-id/api/fail", R"({"x": true})");
  ASSERT_TRUE(failure.has_value());
  EXPECT_EQ(failure->status, 404);
  auto failure_body = parse_body(*failure);
  ASSERT_TRUE(failure_body.has_value());
  EXPECT_EQ((*failure_body)["error"]["code"].asString(), "not_found");
  EXPECT_EQ((*failure_body)["error"]["message"].asString(), "nope");

  auto thrown = send(*fixture.web, "POST", "/plugins/demo-id/api/boom");
  ASSERT_TRUE(thrown.has_value());
  EXPECT_EQ(thrown->status, 500);
  auto thrown_body = parse_body(*thrown);
  ASSERT_TRUE(thrown_body.has_value());
  EXPECT_EQ((*thrown_body)["error"]["code"].asString(), "internal");

  auto unserializable =
      send(*fixture.web, "POST", "/plugins/demo-id/api/unserializable");
  ASSERT_TRUE(unserializable.has_value());
  EXPECT_EQ(unserializable->status, 500);

  fixture.host->close();
}

TEST(PluginWebModuleTest, ExplicitCancelReturnsTimeoutOrNoResponse) {
  TempTree tree;
  tree.write("demo/web/index.html", "<html></html>");
  LoadedFixture fixture = load_plugin(tree, kEchoPlugin);
  auto result = fixture.host->load_all();
  ASSERT_TRUE(result.ok()) << result.error().message;
  ASSERT_TRUE(result.value().errors.empty());

  auto expired = std::make_shared<RequestCancel>(monotonic_ms() - 1);
  std::optional<WebModule::HttpResponse> timed_out;
  fixture.web->handle_http(
      WebModule::HttpRequest{"POST", "/plugins/demo-id/api/echo", "{}"},
      expired, [&timed_out](WebModule::HttpResponse response) {
        timed_out = std::move(response);
      });
  ASSERT_TRUE(timed_out.has_value());
  EXPECT_EQ(timed_out->status, 504);

  auto disconnected = std::make_shared<RequestCancel>();
  disconnected->cancel(StopReason::ClientGone);
  bool called = false;
  fixture.web->handle_http(
      WebModule::HttpRequest{"POST", "/plugins/demo-id/api/echo", "{}"},
      disconnected, [&called](WebModule::HttpResponse) { called = true; });
  EXPECT_FALSE(called);

  fixture.host->close();
}

TEST(PluginWebModuleTest, RegistrationConflictsFailClosed) {
  {
    TempTree tree;
    LoadedFixture fixture = load_plugin(tree, R"(
      if not host.register_action({ path = "/dup", handler = function() return 1 end }) then
        return false, "first dup failed"
      end
      host.register_action({ path = "/dup", handler = function() return 2 end })
    )");
    auto result = fixture.host->load_all();
    ASSERT_TRUE(result.ok()) << result.error().message;
    EXPECT_TRUE(result.value().plugins.empty());
    EXPECT_FALSE(result.value().errors.empty());
    fixture.host->close();
  }

  {
    TempTree tree;
    LoadedFixture fixture = load_plugin(tree, R"(
      local ok, err = host.register_static({ dir = "nope" })
      if ok ~= nil then return false, "expected nil" end
      if type(err) ~= "table" or err.code ~= "invalid_request" then
        return false, "bad error shape"
      end
    )");
    auto result = fixture.host->load_all();
    ASSERT_TRUE(result.ok()) << result.error().message;
    EXPECT_TRUE(result.value().plugins.empty());
    EXPECT_FALSE(result.value().errors.empty());
    fixture.host->close();
  }

  {
    TempTree tree;
    tree.write("demo/web/index.html", "<html></html>");
    LoadedFixture fixture = load_plugin(tree, R"(
      if not host.register_static({ dir = "web" }) then return false, "static failed" end
      host.register_static({ dir = "web" })
    )");
    auto result = fixture.host->load_all();
    ASSERT_TRUE(result.ok()) << result.error().message;
    EXPECT_TRUE(result.value().plugins.empty());
    EXPECT_FALSE(result.value().errors.empty());
    fixture.host->close();
  }

  {
    TempTree tree;
    LoadedFixture fixture = load_plugin(tree, R"(
      host.register_action({ path = "scan", handler = function() return 1 end })
    )");
    auto result = fixture.host->load_all();
    ASSERT_TRUE(result.ok()) << result.error().message;
    EXPECT_TRUE(result.value().plugins.empty());
    EXPECT_FALSE(result.value().errors.empty());
    fixture.host->close();
  }
}

TEST(PluginWebModuleTest, CloseRemovesCommittedRoutes) {
  TempTree tree;
  tree.write("demo/web/index.html", "<html></html>");
  LoadedFixture fixture = load_plugin(tree, kEchoPlugin);
  auto result = fixture.host->load_all();
  ASSERT_TRUE(result.ok()) << result.error().message;
  ASSERT_TRUE(result.value().errors.empty());

  auto before = send(*fixture.web, "GET", "/plugins/demo-id/");
  ASSERT_TRUE(before.has_value());
  EXPECT_EQ(before->status, 200);

  fixture.host->close();

  auto after = send(*fixture.web, "GET", "/plugins/demo-id/");
  ASSERT_TRUE(after.has_value());
  EXPECT_EQ(after->status, 404);

  auto after_action = send(*fixture.web, "POST", "/plugins/demo-id/api/echo");
  ASSERT_TRUE(after_action.has_value());
  EXPECT_EQ(after_action->status, 404);
}

TEST(PluginWebModuleTest, TimeoutAbortsRunningActionAndReports504) {
  TempTree tree;
  tree.write("demo/web/index.html", "<html></html>");
  auto web = std::make_shared<WebModule>(WebModule::Options{1, 4, 40});
  auto wait = std::make_shared<WaitModule>();
  tree.add_plugin("demo", "demo-id", R"(
    host.register_action({ path = "/hang", handler = function()
      local value = host.await_forever()
      return { value = value }
    end })
  )");
  PluginHostOptions options;
  options.plugins_dir = tree.path();
  options.fail_if_all_failed = false;
  options.modules.push_back(wait);
  options.modules.push_back(web);
  PluginHost host(options);
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << result.error().message;
  ASSERT_TRUE(result.value().errors.empty());

  auto response = send(*web, "POST", "/plugins/demo-id/api/hang", "{}");
  ASSERT_TRUE(response.has_value());
  EXPECT_EQ(response->status, 504);
  auto body = parse_body(*response);
  ASSERT_TRUE(body.has_value());
  EXPECT_EQ((*body)["error"]["code"].asString(), "timeout");

  ASSERT_TRUE(wait->wait_for_awaitable("demo-id"));
  host.close();
  EXPECT_TRUE(wait->awaitable_for("demo-id")->cancelled());
}

TEST(PluginWebModuleTest, CloseCancelsRunningActionWith499) {
  TempTree tree;
  tree.write("demo/web/index.html", "<html></html>");
  auto web = std::make_shared<WebModule>(WebModule::Options{1, 4, 30000});
  auto wait = std::make_shared<WaitModule>();
  tree.add_plugin("demo", "demo-id", R"(
    host.register_action({ path = "/hang", handler = function()
      return host.await_forever()
    end })
  )");
  PluginHostOptions options;
  options.plugins_dir = tree.path();
  options.fail_if_all_failed = false;
  options.modules.push_back(wait);
  options.modules.push_back(web);
  PluginHost host(options);
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << result.error().message;
  ASSERT_TRUE(result.value().errors.empty());

  auto promise = std::make_shared<std::promise<WebModule::HttpResponse>>();
  auto future = promise->get_future();
  web->handle_http(
      WebModule::HttpRequest{"POST", "/plugins/demo-id/api/hang", "{}"},
      [promise](WebModule::HttpResponse response) {
        promise->set_value(std::move(response));
      });
  ASSERT_TRUE(wait->wait_for_awaitable("demo-id"));

  host.close();
  ASSERT_EQ(future.wait_for(std::chrono::seconds(5)),
            std::future_status::ready);
  auto response = future.get();
  EXPECT_EQ(response.status, 499);
  auto body = parse_body(response);
  ASSERT_TRUE(body.has_value());
  EXPECT_EQ((*body)["error"]["code"].asString(), "cancelled");
  EXPECT_TRUE(wait->awaitable_for("demo-id")->cancelled());
}

TEST(PluginWebActionPoolTest, QueueFullAndCancellation) {
  ActionPool pool(1, 1);

  std::mutex mutex;
  std::condition_variable cv;
  bool started = false;
  bool release = false;

  std::atomic<int> runs_a{0};
  std::atomic<int> runs_b{0};
  std::atomic<int> aborts_a{0};
  std::atomic<int> aborts_b{0};

  auto make_task = [&](const std::string &plugin_id, bool blocking,
                       std::atomic<int> &runs, std::atomic<int> &aborts) {
    auto task = std::make_shared<ActionPoolTask>();
    task->plugin_id = plugin_id;
    task->cancel = std::make_shared<RequestCancel>();
    task->run = [&, blocking]() {
      if (blocking) {
        std::unique_lock<std::mutex> lock(mutex);
        started = true;
        cv.notify_all();
        cv.wait(lock, [&]() { return release; });
      }
      runs.fetch_add(1);
    };
    task->abort = [&aborts](bool) { aborts.fetch_add(1); };
    return task;
  };

  auto a = make_task("plugin-a", true, runs_a, aborts_a);
  ASSERT_EQ(pool.submit(a), ActionPoolSubmit::Accepted);
  {
    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(
        cv.wait_for(lock, std::chrono::seconds(2), [&]() { return started; }));
  }

  auto b = make_task("plugin-a", false, runs_b, aborts_b);
  ASSERT_EQ(pool.submit(b), ActionPoolSubmit::Accepted);

  auto c = make_task("plugin-a", false, runs_b, aborts_b);
  EXPECT_EQ(pool.submit(c), ActionPoolSubmit::QueueFull);

  pool.cancel_plugin("plugin-a");
  EXPECT_EQ(aborts_a.load(), 1);
  EXPECT_EQ(aborts_b.load(), 1);

  {
    std::lock_guard<std::mutex> lock(mutex);
    release = true;
  }
  cv.notify_all();

  pool.stop();
  EXPECT_EQ(runs_b.load(), 0);
}

} // namespace
