// 通用 Lua 插件宿主的单元测试。
//
// 每个用例在系统临时目录下自建插件树，只验证宿主自身契约：目录扫描、
// manifest/settings 校验、沙箱、setup 生命周期、失败隔离与扩展模块顺序。
// 不访问网络、不读 config.json、不涉及任何媒体库类型。

#include "plugin/plugin_host.h"

#include <gtest/gtest.h>
#include <sol/sol.hpp>

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace fs = std::filesystem;

using musicd::ErrorCode;
using musicd::Status;
using musicd::plugin::LoadedPlugin;
using musicd::plugin::LoadResult;
using musicd::plugin::PluginHost;
using musicd::plugin::PluginHostModule;
using musicd::plugin::PluginHostOptions;
using musicd::plugin::PluginModuleContext;

// 每个用例一棵独立的临时插件树，析构时整体删除。
class TempTree {
public:
  TempTree() {
    static std::atomic<int> counter{0};
    path_ = fs::temp_directory_path() /
            ("musicd_plugin_host_test_" + std::to_string(::getpid()) + "_" +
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

  // 写一个能正常加载的最小插件；body 是 setup 的函数体。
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

// 记录生命周期调用的扩展模块。所有回调都在插件 runner 线程上执行，
// 因此记录必须加锁；测试断言在 load_all/close 返回之后进行。
class RecordingModule final : public PluginHostModule {
public:
  Status install(const PluginModuleContext &ctx) override {
    if (ctx.lua.lua_state() == nullptr || !ctx.host_table.valid() ||
        !ctx.executor || !ctx.executor->alive()) {
      return Status::failure(musicd::Error::make(
          ErrorCode::Internal, "invalid module context"));
    }
    std::lock_guard<std::mutex> lock(mutex_);
    installs.push_back(ctx.plugin_id);
    if (!fail_install_for.empty() && ctx.plugin_id == fail_install_for) {
      return Status::failure(
          musicd::Error::make(ErrorCode::Internal, "install rejected"));
    }
    return Status::success();
  }

  Status commit(const PluginModuleContext &ctx) override {
    std::lock_guard<std::mutex> lock(mutex_);
    commits.push_back(ctx.plugin_id);
    if (!fail_commit_for.empty() && ctx.plugin_id == fail_commit_for) {
      return Status::failure(
          musicd::Error::make(ErrorCode::Internal, "commit rejected"));
    }
    return Status::success();
  }

  void discard(const PluginModuleContext &) noexcept override {
    std::lock_guard<std::mutex> lock(mutex_);
    ++discards;
  }

  void close() noexcept override {
    std::lock_guard<std::mutex> lock(mutex_);
    ++close_calls;
  }

  std::vector<std::string> installs;
  std::vector<std::string> commits;
  int discards = 0;
  int close_calls = 0;
  std::string fail_install_for;
  std::string fail_commit_for;

private:
  std::mutex mutex_;
};

// 测试用 awaitable：完成/取消都只改自己的状态，push_results 把
// (value, nil) 或 (nil, "cancelled") 压入协程。
class FakeAwaitable final : public musicd::plugin::PluginAwaitable {
public:
  explicit FakeAwaitable(std::string value) : value_(std::move(value)) {}

  bool ready() const noexcept override {
    std::lock_guard<std::mutex> lock(mutex_);
    return ready_;
  }

  int push_results(sol::state_view co) override {
    std::lock_guard<std::mutex> lock(mutex_);
    ++pushes_;
    lua_State *L = co.lua_state();
    if (cancelled_) {
      sol::stack::push(L, sol::lua_nil);
      sol::stack::push(L, std::string("cancelled"));
      return 2;
    }
    sol::stack::push(L, value_);
    sol::stack::push(L, sol::lua_nil);
    return 2;
  }

  void cancel() noexcept override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!cancelled_) {
      ++cancels_;
    }
    cancelled_ = true;
    ready_ = true;
  }

  void complete() {
    std::lock_guard<std::mutex> lock(mutex_);
    ready_ = true;
  }

  bool cancelled() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cancelled_;
  }

  int cancels() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cancels_;
  }

  int pushes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pushes_;
  }

private:
  mutable std::mutex mutex_;
  std::string value_;
  bool ready_ = false;
  bool cancelled_ = false;
  int cancels_ = 0;
  int pushes_ = 0;
};

// 记录 call_lua 测试所需的回调、awaitable，并注入等待函数。
class CallLuaModule final : public PluginHostModule {
public:
  struct PluginState {
    std::shared_ptr<musicd::plugin::PluginExecutor> executor;
    sol::protected_function callback;
    mutable std::mutex mutex;
    std::vector<std::shared_ptr<FakeAwaitable>> awaitables;
  };

  Status install(const PluginModuleContext &ctx) override {
    auto state = std::make_shared<PluginState>();
    state->executor = ctx.executor;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      states_[ctx.plugin_id] = state;
    }
    sol::table host = ctx.host_table;
    host["set_callback"] = [state](sol::protected_function fn) {
      state->callback = std::move(fn);
    };
    lua_State *L = ctx.lua.lua_state();
    sol::stack::push(
        L, sol::make_closure(&CallLuaModule::wait_on_slot,
                             static_cast<void *>(state.get())));
    host["wait_on_slot"] = sol::stack::pop<sol::object>(L);
    return Status::success();
  }

  Status commit(const PluginModuleContext &) override {
    return Status::success();
  }

  void discard(const PluginModuleContext &ctx) noexcept override {
    std::shared_ptr<PluginState> state;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      const auto it = states_.find(ctx.plugin_id);
      if (it != states_.end()) {
        state = it->second;
      }
    }
    if (state) {
      state->callback = sol::protected_function();
    }
  }

  void close() noexcept override {}

  std::shared_ptr<PluginState> state_for(const std::string &plugin_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = states_.find(plugin_id);
    return it == states_.end() ? nullptr : it->second;
  }

  std::shared_ptr<FakeAwaitable> awaitable_for(const std::string &plugin_id,
                                               std::size_t index) {
    auto state = state_for(plugin_id);
    if (!state) {
      return nullptr;
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    if (index >= state->awaitables.size()) {
      return nullptr;
    }
    return state->awaitables[index];
  }

private:
  static int wait_on_slot(lua_State *L) {
    auto *state = static_cast<PluginState *>(
        sol::stack::get<void *>(L, lua_upvalueindex(1)));
    auto awaitable = std::make_shared<FakeAwaitable>("awaited");
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      state->awaitables.push_back(awaitable);
    }
    return state->executor->await(awaitable);
  }

  std::mutex mutex_;
  std::map<std::string, std::shared_ptr<PluginState>> states_;
};

// 向 host 表注入 await_* 函数，验证核心协程等待机制。
class AwaitModule final : public PluginHostModule {
public:
  struct PluginState {
    std::shared_ptr<musicd::plugin::PluginExecutor> executor;
    mutable std::mutex mutex;
    std::vector<std::shared_ptr<FakeAwaitable>> awaitables;
  };

  Status install(const PluginModuleContext &ctx) override {
    auto state = std::make_shared<PluginState>();
    state->executor = ctx.executor;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      states_[ctx.plugin_id] = state;
    }
    lua_State *L = ctx.lua.lua_state();
    sol::table host = ctx.host_table;
    add_function(L, host, state.get(), "await_ready", &AwaitModule::await_ready);
    add_function(L, host, state.get(), "await_pending",
                 &AwaitModule::await_pending);
    add_function(L, host, state.get(), "await_cancelled",
                 &AwaitModule::await_cancelled);
    add_function(L, host, state.get(), "track_pending",
                 &AwaitModule::track_pending);
    add_function(L, host, state.get(), "await_forever",
                 &AwaitModule::await_forever);
    add_function(L, host, state.get(), "raw_yield", &AwaitModule::raw_yield);
    return Status::success();
  }

  Status commit(const PluginModuleContext &ctx) override {
    if (!track_in_commit) {
      return Status::success();
    }
    std::shared_ptr<PluginState> state;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      const auto it = states_.find(ctx.plugin_id);
      if (it != states_.end()) {
        state = it->second;
      }
    }
    if (!state) {
      return Status::success();
    }
    auto awaitable = std::make_shared<FakeAwaitable>("commit-tracked");
    record(state.get(), awaitable);
    ctx.executor->track(awaitable);
    return Status::success();
  }

  void discard(const PluginModuleContext &) noexcept override {}

  // 保留状态供测试在宿主关闭后检查；模块对象析构时整体释放。
  void close() noexcept override {}

  std::shared_ptr<FakeAwaitable> awaitable_for(const std::string &plugin_id,
                                               std::size_t index = 0) {
    std::shared_ptr<PluginState> state;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      const auto it = states_.find(plugin_id);
      if (it == states_.end()) {
        return nullptr;
      }
      state = it->second;
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    if (index >= state->awaitables.size()) {
      return nullptr;
    }
    return state->awaitables[index];
  }

  bool track_in_commit = false;

private:
  // 这些函数可能经 executor->await 触发 lua_yield，因此保持 raw
  // lua_CFunction，只通过 sol2 注册闭包并读取 upvalue。
  static void add_function(lua_State *L, sol::table &host, PluginState *state,
                           const char *name, lua_CFunction fn) {
    sol::stack::push(L, sol::make_closure(fn, static_cast<void *>(state)));
    host[name] = sol::stack::pop<sol::object>(L);
  }

  static PluginState *state_of(lua_State *L) {
    return static_cast<PluginState *>(
        sol::stack::get<void *>(L, lua_upvalueindex(1)));
  }

  static void record(PluginState *state,
                     std::shared_ptr<FakeAwaitable> awaitable) {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->awaitables.push_back(std::move(awaitable));
  }

  static int await_ready(lua_State *L) {
    PluginState *state = state_of(L);
    auto awaitable = std::make_shared<FakeAwaitable>("ready-value");
    awaitable->complete();
    record(state, awaitable);
    return state->executor->await(awaitable);
  }

  static int await_pending(lua_State *L) {
    PluginState *state = state_of(L);
    auto awaitable = std::make_shared<FakeAwaitable>("pending-value");
    record(state, awaitable);
    auto executor = state->executor;
    std::thread([awaitable, executor]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      awaitable->complete();
      executor->post([] {});
    }).detach();
    return executor->await(awaitable);
  }

  static int await_cancelled(lua_State *L) {
    PluginState *state = state_of(L);
    auto awaitable = std::make_shared<FakeAwaitable>("never");
    awaitable->cancel();
    record(state, awaitable);
    return state->executor->await(awaitable);
  }

  static int track_pending(lua_State *L) {
    PluginState *state = state_of(L);
    auto awaitable = std::make_shared<FakeAwaitable>("tracked");
    record(state, awaitable);
    state->executor->track(awaitable);
    return 0;
  }

  static int await_forever(lua_State *L) {
    PluginState *state = state_of(L);
    auto awaitable = std::make_shared<FakeAwaitable>("forever");
    record(state, awaitable);
    return state->executor->await(awaitable);
  }

  // 裸 yield 原语：用于验证没有等待对象时宿主拒绝非 await 挂起。
  static int raw_yield(lua_State *L) { return lua_yield(L, 0); }

  std::mutex mutex_;
  std::map<std::string, std::shared_ptr<PluginState>> states_;
};

PluginHostOptions options_for(const TempTree &tree,
                              std::vector<std::shared_ptr<PluginHostModule>> modules = {}) {
  PluginHostOptions options;
  options.plugins_dir = tree.path();
  options.modules = std::move(modules);
  return options;
}

bool has_error_containing(const LoadResult &result, const std::string &text) {
  for (const auto &error : result.errors) {
    if (error.find(text) != std::string::npos) {
      return true;
    }
  }
  return false;
}

using CallState = CallLuaModule::PluginState;

musicd::plugin::LuaCallStatus invoke_callback(
    const std::shared_ptr<CallState> &state,
    const std::function<void(sol::state_view)> &push_args, int arg_count,
    const std::function<bool(sol::state_view, int, std::string &)> &read_results,
    std::shared_ptr<musicd::RequestCancel> cancel, std::string &error) {
  auto push = [state, push_args, arg_count](sol::state_view lua) {
    if (!state || !state->callback.valid()) {
      return -1;
    }
    sol::stack::push(lua, state->callback);
    if (push_args) {
      push_args(lua);
    }
    return arg_count;
  };
  return state->executor->call_lua(push, read_results, std::move(cancel), error);
}

bool wait_for_awaitable(const std::shared_ptr<CallLuaModule> &module,
                        const std::string &plugin_id, std::size_t index) {
  for (int i = 0; i < 200; ++i) {
    if (module->awaitable_for(plugin_id, index)) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return false;
}

std::string invoke_string_command(
    const std::shared_ptr<CallState> &state, const std::string &command,
    musicd::plugin::LuaCallStatus *out_status = nullptr,
    std::string *out_error = nullptr) {
  std::string value;
  std::string error;
  const auto status = invoke_callback(
      state,
      [&](sol::state_view lua) { sol::stack::push(lua, command); }, 1,
      [&](sol::state_view lua, int count, std::string &read_error) {
        if (count < 1) {
          read_error = "expected at least 1 result";
          return false;
        }
        value = sol::stack::get<std::string>(lua.lua_state(), 1);
        return true;
      },
      {}, error);
  if (out_status) {
    *out_status = status;
  }
  if (out_error) {
    *out_error = error;
  }
  return value;
}

} // namespace

TEST(PluginHostTest, EmptyDirectoryLoadsNothing) {
  TempTree tree;
  PluginHost host(options_for(tree));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok());
  EXPECT_TRUE(result.value().plugins.empty());
  EXPECT_TRUE(result.value().errors.empty());
}

TEST(PluginHostTest, MissingDirectoryIsTreatedAsNoPlugins) {
  TempTree tree;
  PluginHostOptions options;
  options.plugins_dir = tree.path() / "does-not-exist";
  PluginHost host(options);

  auto result = host.load_all();
  ASSERT_TRUE(result.ok());
  EXPECT_TRUE(result.value().plugins.empty());
  EXPECT_TRUE(has_error_containing(result.value(), "插件目录不存在"));
}

TEST(PluginHostTest, MissingDirectoryFailsInStrictMode) {
  TempTree tree;
  PluginHostOptions options;
  options.plugins_dir = tree.path() / "does-not-exist";
  options.strict = true;
  PluginHost host(options);

  auto result = host.load_all();
  ASSERT_FALSE(result.ok());
  EXPECT_NE(result.error().message.find("插件目录不存在"), std::string::npos);
}

TEST(PluginHostTest, DirectoryWithoutManifestIsSkipped) {
  TempTree tree;
  tree.write("no-manifest/main.lua", "function setup() end\n");
  tree.write("not-a-plugin.txt", "hello");

  PluginHost host(options_for(tree));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok());
  EXPECT_TRUE(result.value().plugins.empty());
  EXPECT_TRUE(result.value().errors.empty());
}

TEST(PluginHostTest, LoadsSimplePluginAndPassesContextToModules) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", "");
  auto module = std::make_shared<RecordingModule>();

  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok());
  ASSERT_EQ(result.value().plugins.size(), 1u);
  EXPECT_EQ(result.value().plugins[0].id, "demo-id");
  EXPECT_EQ(result.value().plugins[0].directory, tree.path() / "demo");
  EXPECT_TRUE(result.value().errors.empty());
  EXPECT_EQ(module->installs, std::vector<std::string>{"demo-id"});
  EXPECT_EQ(module->commits, std::vector<std::string>{"demo-id"});

  host.close();
  EXPECT_EQ(module->discards, 1);
  EXPECT_EQ(module->close_calls, 1);
}

TEST(PluginHostTest, SetupReceivesHostTableAndSettings) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
    if type(host) ~= "table" then return false, "host is not a table" end
    if type(settings) ~= "table" then return false, "settings is not a table" end
    if settings.greeting ~= "hello" then return false, "missing greeting" end
    if settings.count ~= 3 then return false, "missing count" end
  )",
                  R"({"greeting": "hello", "count": 3})");

  PluginHost host(options_for(tree));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  EXPECT_EQ(result.value().plugins.size(), 1u);
}

TEST(PluginHostTest, EmptySettingsIsAnEmptyTable) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
    if type(settings) ~= "table" then return false, "settings is not a table" end
    if next(settings) ~= nil then return false, "settings is not empty" end
  )");

  PluginHost host(options_for(tree));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  EXPECT_EQ(result.value().plugins.size(), 1u);
}

TEST(PluginHostTest, SandboxExposesOnlyAllowedRuntime) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
    local forbidden = {
      "print", "collectgarbage", "dofile", "loadfile", "load", "warn",
      "package", "io", "os", "debug", "coroutine",
    }
    for _, name in ipairs(forbidden) do
      if _G[name] ~= nil then return false, "forbidden global leaked: " .. name end
    end
    if type(require) ~= "function" then return false, "require missing" end
    if type(string.format) ~= "function" then return false, "string missing" end
    if type(table.insert) ~= "function" then return false, "table missing" end
    if type(math.floor) ~= "function" then return false, "math missing" end
    if type(utf8.len) ~= "function" then return false, "utf8 missing" end
    if type(host.log.info) ~= "function" then return false, "host.log missing" end
    if type(host.time.now_ms) ~= "function" then return false, "host.time missing" end
    if type(host.json.encode) ~= "function" then return false, "host.json missing" end
    if host.http ~= nil then return false, "host.http should not exist yet" end
    if host.register_library ~= nil then return false, "media module not installed" end
  )");

  PluginHost host(options_for(tree));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  EXPECT_EQ(result.value().plugins.size(), 1u);
}

TEST(PluginHostTest, RequireLoadsDottedModulesWithCacheAndNesting) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
    local wrapper1 = require("lib.wrapper")
    local wrapper2 = require("lib.wrapper")
    if wrapper1 ~= wrapper2 then return false, "module not cached" end
    local counter = require("lib.counter")
    if wrapper1.inc() ~= 1 or wrapper2.inc() ~= 2 then
      return false, "nested module instance was not shared"
    end
    if counter.bump(counter) ~= 3 then return false, "wrong counter" end
    if _G.counter_loads ~= 1 then return false, "counter loaded twice" end

    local side1 = require("lib.side_effect")
    local side2 = require("lib.side_effect")
    if side1 ~= true or side2 ~= true then
      return false, "module returning nil must cache true"
    end
    if _G.side_effect_loads ~= 1 then
      return false, "nil-returning module ran twice"
    end

    local false1 = require("lib.returns_false")
    local false2 = require("lib.returns_false")
    if false1 ~= false or false2 ~= false then
      return false, "false module result was not cached as false"
    end
    if _G.false_loads ~= 1 then return false, "false module ran twice" end
  )");

  tree.write("demo/lib/counter.lua", R"(
    _G.counter_loads = (_G.counter_loads or 0) + 1
    return {
      count = 0,
      bump = function(self)
        self.count = self.count + 1
        return self.count
      end,
    }
  )");
  tree.write("demo/lib/wrapper.lua", R"(
    local counter = require("lib.counter")
    return {
      inc = function()
        counter.count = counter.count + 1
        return counter.count
      end,
    }
  )");
  tree.write("demo/lib/side_effect.lua", R"(
    _G.side_effect_loads = (_G.side_effect_loads or 0) + 1
  )");
  tree.write("demo/lib/returns_false.lua", R"(
    _G.false_loads = (_G.false_loads or 0) + 1
    return false
  )");

  PluginHost host(options_for(tree));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  EXPECT_EQ(result.value().plugins.size(), 1u);
  EXPECT_TRUE(result.value().errors.empty());
}

TEST(PluginHostTest, RequireRejectsInvalidModuleNames) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
    local bad = {
      "", ".", "..", ".foo", "foo.", "foo..bar", "../secret", "a/b",
      "a\\b", "/abs", "a b", "a\0b",
    }
    for _, name in ipairs(bad) do
      local ok = pcall(require, name)
      if ok then return false, "accepted invalid name: " .. string.format("%q", name) end
    end
    if pcall(require) then return false, "accepted missing argument" end
    if pcall(require, 123) then return false, "accepted non-string name" end
    if pcall(require, "a", "b") then return false, "accepted extra argument" end
  )");

  PluginHost host(options_for(tree));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  EXPECT_EQ(result.value().plugins.size(), 1u);
  EXPECT_TRUE(result.value().errors.empty());
}

TEST(PluginHostTest, RequireRejectsMissingAndEscapingModules) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
    local ok, err = pcall(require, "missing")
    if ok or not tostring(err):find("找不到") then
      return false, "missing module error: " .. tostring(err)
    end
    local ok2, err2 = pcall(require, "escape")
    if ok2 or not tostring(err2):find("插件目录内") then
      return false, "escape module error: " .. tostring(err2)
    end
    local ok3, err3 = pcall(require, "nested.escape")
    if ok3 or not tostring(err3):find("插件目录内") then
      return false, "nested escape module error: " .. tostring(err3)
    end
  )");
  tree.write("outside.lua", "return {escaped = true}\n");
  tree.write("outside_dir/leaf.lua", "return {escaped = true}\n");
  std::error_code ec;
  fs::create_symlink(tree.path() / "outside.lua",
                     tree.path() / "demo" / "escape.lua", ec);
  ASSERT_FALSE(ec) << ec.message();
  fs::create_directories(tree.path() / "demo" / "nested");
  ec.clear();
  fs::create_symlink(tree.path() / "outside_dir",
                     tree.path() / "demo" / "nested" / "escape.lua", ec);
  ASSERT_FALSE(ec) << ec.message();

  PluginHost host(options_for(tree));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  EXPECT_EQ(result.value().plugins.size(), 1u);
  EXPECT_TRUE(result.value().errors.empty());
}

TEST(PluginHostTest, RequireRejectsCyclesAndCleansLoadingState) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
    local ok, err = pcall(require, "cycle.a")
    if ok or not tostring(err):find("循环") then
      return false, "cycle error: " .. tostring(err)
    end
    local ok2, err2 = pcall(require, "cycle.a")
    if ok2 or not tostring(err2):find("循环") then
      return false, "cycle retry error: " .. tostring(err2)
    end
    local good = require("good")
    if good.value ~= 7 then return false, "good module after cycle" end
  )");
  tree.write("demo/cycle/a.lua", "return require('cycle.b')\n");
  tree.write("demo/cycle/b.lua", "return require('cycle.a')\n");
  tree.write("demo/good.lua", "return {value = 7}\n");

  PluginHost host(options_for(tree));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  EXPECT_EQ(result.value().plugins.size(), 1u);
  EXPECT_TRUE(result.value().errors.empty());
}

TEST(PluginHostTest, RequireSurfacesLoadAndRuntimeErrors) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
    local ok, err = pcall(require, "broken_syntax")
    if ok or not tostring(err):find("加载模块失败") then
      return false, "syntax error: " .. tostring(err)
    end
    local ok2, err2 = pcall(require, "broken_runtime")
    if ok2 or not tostring(err2):find("执行模块失败") then
      return false, "runtime error: " .. tostring(err2)
    end
    if _G.runtime_started ~= 1 then return false, "runtime module not entered" end
  )");
  tree.write("demo/broken_syntax.lua", "return {\n");
  tree.write("demo/broken_runtime.lua", R"(
    _G.runtime_started = (_G.runtime_started or 0) + 1
    error("module boom")
  )");

  PluginHost host(options_for(tree));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  EXPECT_EQ(result.value().plugins.size(), 1u);
  EXPECT_TRUE(result.value().errors.empty());
}

TEST(PluginHostTest, HostJsonRoundTrips) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
    local decoded = host.json.decode('{"a": [1, 2], "b": "x", "c": true}')
    if type(decoded) ~= "table" then return false, "decode result is not a table" end
    if decoded.a[1] ~= 1 or decoded.a[2] ~= 2 then return false, "array decode" end
    if decoded.b ~= "x" or decoded.c ~= true then return false, "object decode" end
    local encoded = host.json.encode({list = {1, 2}, flag = true})
    if type(encoded) ~= "string" then return false, "encode result is not a string" end
    local back = host.json.decode(encoded)
    if back.list[2] ~= 2 or back.flag ~= true then return false, "round trip" end
    local bad, err = host.json.decode("{not json")
    if bad ~= nil or type(err) ~= "string" then return false, "bad json accepted" end
    local cyclic = {}
    cyclic.self = cyclic
    local value, cycle_err = host.json.encode(cyclic)
    if value ~= nil or type(cycle_err) ~= "string" then return false, "cycle accepted" end
  )");

  PluginHost host(options_for(tree));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  EXPECT_EQ(result.value().plugins.size(), 1u);
}

TEST(PluginHostTest, SetupMayReturnTrue) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", "return true");
  PluginHost host(options_for(tree));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  EXPECT_EQ(result.value().plugins.size(), 1u);
}

TEST(PluginHostTest, SetupReturningFalseFailsOnlyThatPlugin) {
  TempTree tree;
  tree.add_plugin("01-good", "good", "");
  tree.add_plugin("02-bad", "bad", R"(return false, "nope")");
  auto module = std::make_shared<RecordingModule>();

  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok());
  ASSERT_EQ(result.value().plugins.size(), 1u);
  EXPECT_EQ(result.value().plugins[0].id, "good");
  ASSERT_EQ(result.value().errors.size(), 1u);
  EXPECT_NE(result.value().errors[0].find("plugin 'bad'"), std::string::npos);
  EXPECT_NE(result.value().errors[0].find("nope"), std::string::npos);
  EXPECT_EQ(module->commits, std::vector<std::string>{"good"});

  host.close();
  // 加载失败时先 discard 一次；close 时正常插件也会收到 discard。
  EXPECT_EQ(module->discards, 2);
}

TEST(PluginHostTest, SetupReturningNilFailsPlugin) {
  TempTree tree;
  tree.add_plugin("01-good", "good", "");
  tree.add_plugin("02-bad", "bad", "return nil");
  PluginHost host(options_for(tree));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok());
  EXPECT_EQ(result.value().plugins.size(), 1u);
  ASSERT_EQ(result.value().errors.size(), 1u);
  EXPECT_NE(result.value().errors[0].find("setup 失败"), std::string::npos);
}

TEST(PluginHostTest, SetupRuntimeErrorFailsOnlyThatPlugin) {
  TempTree tree;
  tree.add_plugin("01-good", "good", "");
  tree.add_plugin("02-bad", "bad", R"(error("boom"))");
  PluginHost host(options_for(tree));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok());
  EXPECT_EQ(result.value().plugins.size(), 1u);
  ASSERT_EQ(result.value().errors.size(), 1u);
  EXPECT_NE(result.value().errors[0].find("boom"), std::string::npos);
}

TEST(PluginHostTest, SetupYieldIsRejected) {
  TempTree tree;
  tree.add_plugin("01-good", "good", "");
  tree.add_plugin("02-bad", "bad", R"(coroutine.yield())");
  PluginHost host(options_for(tree));
  auto result = host.load_all();

  // coroutine 库不可用，所以这里只能验证它按普通运行时错误失败；
  // 宿主对 LUA_YIELD 的专门处理由实现保证。
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(result.value().plugins.size(), 1u);
  ASSERT_EQ(result.value().errors.size(), 1u);
  EXPECT_NE(result.value().errors[0].find("coroutine"), std::string::npos);
}

TEST(PluginHostTest, AllCandidatesFailingFailsEvenWhenNotStrict) {
  TempTree tree;
  tree.add_plugin("bad", "bad", R"(return false, "nope")");
  PluginHost host(options_for(tree));
  auto result = host.load_all();

  ASSERT_FALSE(result.ok());
  EXPECT_NE(result.error().message.find("nope"), std::string::npos);
}

TEST(PluginHostTest, AllCandidatesFailingCanBeNonFatal) {
  TempTree tree;
  tree.add_plugin("bad", "bad", R"(return false, "nope")");
  PluginHostOptions options = options_for(tree);
  options.fail_if_all_failed = false;
  PluginHost host(std::move(options));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok());
  EXPECT_TRUE(result.value().plugins.empty());
  ASSERT_EQ(result.value().errors.size(), 1u);
  EXPECT_NE(result.value().errors[0].find("nope"), std::string::npos);
}

TEST(PluginHostTest, StrictModeWinsOverAllFailureSwitch) {
  TempTree tree;
  tree.add_plugin("bad", "bad", R"(return false, "nope")");
  PluginHostOptions options = options_for(tree);
  options.fail_if_all_failed = false;
  options.strict = true;
  PluginHost host(std::move(options));
  auto result = host.load_all();

  ASSERT_FALSE(result.ok());
  EXPECT_NE(result.error().message.find("nope"), std::string::npos);
}

TEST(PluginHostTest, StrictModeFailsWhenAnyPluginFails) {
  TempTree tree;
  tree.add_plugin("01-good", "good", "");
  tree.add_plugin("02-bad", "bad", R"(return false, "nope")");

  PluginHostOptions options = options_for(tree);
  options.strict = true;
  PluginHost host(std::move(options));
  auto result = host.load_all();

  ASSERT_FALSE(result.ok());
  EXPECT_NE(result.error().message.find("nope"), std::string::npos);
}

TEST(PluginHostTest, CommitOrderFollowsDirectoryOrder) {
  TempTree tree;
  tree.add_plugin("02-b", "plugin-b", "");
  tree.add_plugin("01-a", "plugin-a", "");
  tree.add_plugin("03-c", "plugin-c", "");
  auto module = std::make_shared<RecordingModule>();

  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok());
  ASSERT_EQ(result.value().plugins.size(), 3u);
  EXPECT_EQ(result.value().plugins[0].id, "plugin-a");
  EXPECT_EQ(result.value().plugins[1].id, "plugin-b");
  EXPECT_EQ(result.value().plugins[2].id, "plugin-c");
  EXPECT_EQ(module->commits,
            (std::vector<std::string>{"plugin-a", "plugin-b", "plugin-c"}));
}

TEST(PluginHostTest, CommitFailureFailsOnlyThatPlugin) {
  TempTree tree;
  tree.add_plugin("01-good", "good", "");
  tree.add_plugin("02-bad", "bad", "");
  auto module = std::make_shared<RecordingModule>();
  module->fail_commit_for = "bad";

  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok());
  ASSERT_EQ(result.value().plugins.size(), 1u);
  EXPECT_EQ(result.value().plugins[0].id, "good");
  ASSERT_EQ(result.value().errors.size(), 1u);
  EXPECT_NE(result.value().errors[0].find("commit rejected"), std::string::npos);

  host.close();
  EXPECT_EQ(module->discards, 2);
}

TEST(PluginHostTest, ModuleInstallFailureFailsOnlyThatPlugin) {
  TempTree tree;
  tree.add_plugin("01-good", "good", "");
  tree.add_plugin("02-bad", "bad", "");
  auto module = std::make_shared<RecordingModule>();
  module->fail_install_for = "bad";

  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok());
  ASSERT_EQ(result.value().plugins.size(), 1u);
  EXPECT_EQ(result.value().plugins[0].id, "good");
  ASSERT_EQ(result.value().errors.size(), 1u);
  EXPECT_NE(result.value().errors[0].find("install rejected"), std::string::npos);
  EXPECT_EQ(module->commits, std::vector<std::string>{"good"});
}

TEST(PluginHostTest, ModuleReceivesDiscardWhenEntryFailsToLoad) {
  TempTree tree;
  tree.write("bad/manifest.json",
             R"({"id": "bad", "entry": "main.lua"})");
  tree.write("bad/main.lua", "function setup( host, settings\n");
  auto module = std::make_shared<RecordingModule>();

  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();

  ASSERT_FALSE(result.ok());
  EXPECT_EQ(module->discards, 1);
  host.close();
  EXPECT_EQ(module->discards, 1); // discard 不会重复
  EXPECT_EQ(module->close_calls, 1);
}

TEST(PluginHostTest, CloseIsIdempotent) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", "");
  auto module = std::make_shared<RecordingModule>();

  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok());

  host.close();
  host.close();
  host.close();

  EXPECT_EQ(module->discards, 1);
  EXPECT_EQ(module->close_calls, 1);
}

TEST(PluginHostTest, LoadAllCanOnlyBeCalledOnce) {
  TempTree tree;
  PluginHost host(options_for(tree));

  ASSERT_TRUE(host.load_all().ok());
  auto second = host.load_all();
  ASSERT_FALSE(second.ok());
  EXPECT_EQ(second.error().code, ErrorCode::InvalidRequest);
}

TEST(PluginHostTest, LoadAllAfterCloseFails) {
  TempTree tree;
  PluginHost host(options_for(tree));
  host.close();

  auto result = host.load_all();
  ASSERT_FALSE(result.ok());
  EXPECT_NE(result.error().message.find("已关闭"), std::string::npos);
}

// ---- manifest / settings 校验 -------------------------------------------

TEST(PluginHostTest, InvalidManifestsFailWithReasons) {
  struct Case {
    std::string name;
    std::string manifest;
    std::string expected;
  };
  const std::vector<Case> cases = {
      {"no-id", R"({})", "manifest.id 必须是字符串"},
      {"numeric-id", R"({"id": 7})", "manifest.id 必须是字符串"},
      {"dot-id", R"({"id": ".."})", "manifest.id 非法"},
      {"slash-id", R"({"id": "a/b"})", "manifest.id 非法"},
      {"long-id",
       R"({"id": ")" + std::string(65, 'a') + R"("})",
       "manifest.id 非法"},
      {"no-entry", R"({"id": "x"})", "manifest.entry 必须是字符串"},
      {"absolute-entry",
       R"({"id": "x", "entry": "/tmp/evil.lua"})",
       "manifest.entry 必须是相对路径"},
      {"escaping-entry",
       R"({"id": "x", "entry": "../evil.lua"})",
       "manifest.entry 必须位于插件目录内"},
      {"missing-entry",
       R"({"id": "x", "entry": "missing.lua"})",
       "manifest.entry 不是普通文件"},
      {"invalid-json", "{", "不是合法的 JSON 对象"},
      {"array-manifest", R"([1, 2])", "不是合法的 JSON 对象"},
  };

  for (const auto &test : cases) {
    TempTree tree;
    tree.write("plugin/manifest.json", test.manifest);
    tree.write("plugin/main.lua", "function setup() end\n");

    PluginHostOptions options = options_for(tree);
    options.strict = true;
    PluginHost host(std::move(options));
    auto result = host.load_all();

    ASSERT_FALSE(result.ok()) << test.name;
    EXPECT_NE(result.error().message.find(test.expected), std::string::npos)
        << test.name << ": " << result.error().message;
  }
}

TEST(PluginHostTest, InvalidSettingsFailThePlugin) {
  TempTree tree;
  tree.add_plugin("01-good", "good", "");
  tree.add_plugin("02-bad", "bad", "", "{not json");

  PluginHost host(options_for(tree));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok());
  EXPECT_EQ(result.value().plugins.size(), 1u);
  ASSERT_EQ(result.value().errors.size(), 1u);
  EXPECT_NE(result.value().errors[0].find("settings"), std::string::npos);
}

TEST(PluginHostTest, DuplicateManifestIdRejectsLaterDirectory) {
  TempTree tree;
  tree.add_plugin("01-first", "same-id", "");
  tree.add_plugin("02-second", "same-id", "");
  tree.add_plugin("03-other", "other-id", "");

  PluginHost host(options_for(tree));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok());
  ASSERT_EQ(result.value().plugins.size(), 2u);
  EXPECT_EQ(result.value().plugins[0].id, "same-id");
  EXPECT_EQ(result.value().plugins[1].id, "other-id");
  ASSERT_EQ(result.value().errors.size(), 1u);
  EXPECT_NE(result.value().errors[0].find("重复的插件 id"), std::string::npos);
}

TEST(PluginHostTest, DuplicateManifestIdFailsStrictMode) {
  TempTree tree;
  tree.add_plugin("01-first", "same-id", "");
  tree.add_plugin("02-second", "same-id", "");

  PluginHostOptions options = options_for(tree);
  options.strict = true;
  PluginHost host(std::move(options));
  auto result = host.load_all();

  ASSERT_FALSE(result.ok());
  EXPECT_NE(result.error().message.find("重复的插件 id"), std::string::npos);
}

TEST(PluginHostTest, EntryWithoutSetupFunctionFails) {
  TempTree tree;
  tree.write("bad/manifest.json",
             R"({"id": "bad", "entry": "main.lua"})");
  tree.write("bad/main.lua", "local x = 1\n");

  PluginHost host(options_for(tree));
  auto result = host.load_all();

  ASSERT_FALSE(result.ok());
  EXPECT_NE(result.error().message.find("setup"), std::string::npos);
}

TEST(PluginHostTest, AwaitReturnsImmediatelyReadyValue) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
local value, err = host.await_ready()
if value ~= "ready-value" or err ~= nil then
  error("unexpected await result")
end
)");
  auto module = std::make_shared<AwaitModule>();
  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok());
  ASSERT_EQ(result.value().plugins.size(), 1u);
  EXPECT_TRUE(result.value().errors.empty());
  ASSERT_NE(module->awaitable_for("demo-id"), nullptr);
  EXPECT_EQ(module->awaitable_for("demo-id")->pushes(), 1);
}

TEST(PluginHostTest, AwaitResumesAfterWorkerThreadCompletes) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
local before = host.time.monotonic_ms()
local value, err = host.await_pending()
local after = host.time.monotonic_ms()
if value ~= "pending-value" or err ~= nil then
  error("unexpected await result")
end
if after - before < 10 then
  error("await did not suspend")
end
)");
  auto module = std::make_shared<AwaitModule>();
  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok());
  ASSERT_EQ(result.value().plugins.size(), 1u);
  EXPECT_TRUE(result.value().errors.empty());
}

TEST(PluginHostTest, AwaitReturnsCancelledError) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
local value, err = host.await_cancelled()
if value ~= nil or err ~= "cancelled" then
  error("unexpected cancelled result")
end
)");
  auto module = std::make_shared<AwaitModule>();
  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok());
  ASSERT_EQ(result.value().plugins.size(), 1u);
  EXPECT_TRUE(result.value().errors.empty());
}

TEST(PluginHostTest, TrackedAwaitableIsCancelledWhenInvocationEnds) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", "host.track_pending()");
  auto module = std::make_shared<AwaitModule>();
  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok());
  ASSERT_EQ(result.value().plugins.size(), 1u);
  auto awaitable = module->awaitable_for("demo-id");
  ASSERT_NE(awaitable, nullptr);
  EXPECT_TRUE(awaitable->cancelled());
  EXPECT_EQ(awaitable->cancels(), 1);
}

TEST(PluginHostTest, TrackWithoutInvocationCancelsImmediately) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", "");
  auto module = std::make_shared<AwaitModule>();
  module->track_in_commit = true;
  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok());
  ASSERT_EQ(result.value().plugins.size(), 1u);
  auto awaitable = module->awaitable_for("demo-id");
  ASSERT_NE(awaitable, nullptr);
  EXPECT_TRUE(awaitable->cancelled());
  EXPECT_EQ(awaitable->cancels(), 1);
}

TEST(PluginHostTest, RawYieldWithoutAwaitableFailsOnlyThatPlugin) {
  TempTree tree;
  tree.add_plugin("01-good", "good", "");
  tree.add_plugin("02-bad", "bad", "host.raw_yield()");
  auto module = std::make_shared<AwaitModule>();
  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok());
  ASSERT_EQ(result.value().plugins.size(), 1u);
  EXPECT_EQ(result.value().plugins[0].id, "good");
  ASSERT_EQ(result.value().errors.size(), 1u);
  EXPECT_NE(result.value().errors[0].find("挂起"), std::string::npos);
}

TEST(PluginHostTest, CloseAwaitIsCancelledAfterTimeout) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
function close()
  host.await_forever()
end
)");
  auto module = std::make_shared<AwaitModule>();
  PluginHost host(options_for(tree, {module}));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok());
  ASSERT_EQ(result.value().plugins.size(), 1u);
  host.close();

  auto awaitable = module->awaitable_for("demo-id");
  ASSERT_NE(awaitable, nullptr);
  EXPECT_TRUE(awaitable->cancelled());
}

TEST(PluginHostTest, CallLuaPassesArgumentsAndReadsResults) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
host.set_callback(function(a, b)
  return a + b, "ok"
end)
)");
  auto module = std::make_shared<CallLuaModule>();
  PluginHost host(options_for(tree, {module}));
  auto loaded = host.load_all();
  ASSERT_TRUE(loaded.ok()) << (loaded.ok() ? "" : loaded.error().message);

  auto state = module->state_for("demo-id");
  ASSERT_NE(state, nullptr);
  std::int64_t sum = 0;
  std::string label;
  std::string error;
  const auto status = invoke_callback(
      state,
      [](sol::state_view lua) {
        lua_pushinteger(lua.lua_state(), 2);
        lua_pushinteger(lua.lua_state(), 3);
      },
      2,
      [&](sol::state_view lua, int count, std::string &read_error) {
        if (count != 2) {
          read_error = "expected 2 results";
          return false;
        }
        sum = sol::stack::get<std::int64_t>(lua.lua_state(), 1);
        label = sol::stack::get<std::string>(lua.lua_state(), 2);
        return true;
      },
      {}, error);

  EXPECT_EQ(status, musicd::plugin::LuaCallStatus::Ok) << error;
  EXPECT_EQ(sum, 5);
  EXPECT_EQ(label, "ok");
}

TEST(PluginHostTest, CallLuaInterleavesPendingCallsWithoutBlockingRunner) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
host.set_callback(function(slot)
  local value = host.wait_on_slot()
  return slot, value
end)
)");
  auto module = std::make_shared<CallLuaModule>();
  PluginHost host(options_for(tree, {module}));
  auto loaded = host.load_all();
  ASSERT_TRUE(loaded.ok()) << (loaded.ok() ? "" : loaded.error().message);
  auto state = module->state_for("demo-id");
  ASSERT_NE(state, nullptr);

  struct Outcome {
    musicd::plugin::LuaCallStatus status =
        musicd::plugin::LuaCallStatus::Error;
    std::int64_t slot = 0;
    std::string value;
    std::string error;
  };
  auto start = [&](std::int64_t slot, Outcome &outcome,
                   std::atomic<bool> &finished) {
    std::thread([&, slot]() {
      outcome.status = invoke_callback(
          state,
          [slot](sol::state_view lua) {
            lua_pushinteger(lua.lua_state(), slot);
          },
          1,
          [&](sol::state_view lua, int count, std::string &read_error) {
            if (count != 2) {
              read_error = "expected 2 results";
              return false;
            }
            outcome.slot = sol::stack::get<std::int64_t>(lua.lua_state(), 1);
            outcome.value = sol::stack::get<std::string>(lua.lua_state(), 2);
            return true;
          },
          {}, outcome.error);
      finished.store(true);
    }).detach();
  };

  Outcome first;
  Outcome second;
  std::atomic<bool> first_finished{false};
  std::atomic<bool> second_finished{false};
  start(10, first, first_finished);
  ASSERT_TRUE(wait_for_awaitable(module, "demo-id", 0));
  start(20, second, second_finished);
  ASSERT_TRUE(wait_for_awaitable(module, "demo-id", 1));

  auto second_awaitable = module->awaitable_for("demo-id", 1);
  ASSERT_NE(second_awaitable, nullptr);
  second_awaitable->complete();
  state->executor->post([] {});
  for (int i = 0; i < 200 && !second_finished.load(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  ASSERT_TRUE(second_finished.load());
  EXPECT_EQ(second.status, musicd::plugin::LuaCallStatus::Ok) << second.error;
  EXPECT_EQ(second.slot, 20);
  EXPECT_EQ(second.value, "awaited");
  EXPECT_FALSE(first_finished.load());

  auto first_awaitable = module->awaitable_for("demo-id", 0);
  ASSERT_NE(first_awaitable, nullptr);
  first_awaitable->complete();
  state->executor->post([] {});
  for (int i = 0; i < 200 && !first_finished.load(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  ASSERT_TRUE(first_finished.load());
  EXPECT_EQ(first.status, musicd::plugin::LuaCallStatus::Ok) << first.error;
  EXPECT_EQ(first.slot, 10);
  EXPECT_EQ(first.value, "awaited");
}

TEST(PluginHostTest, CallLuaStopsAfterCancellationWithoutSuspendingAgain) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
host.set_callback(function()
  local first = host.wait_on_slot()
  local second = host.wait_on_slot()
  return first, second
end)
)");
  auto module = std::make_shared<CallLuaModule>();
  PluginHost host(options_for(tree, {module}));
  auto loaded = host.load_all();
  ASSERT_TRUE(loaded.ok()) << (loaded.ok() ? "" : loaded.error().message);
  auto state = module->state_for("demo-id");
  ASSERT_NE(state, nullptr);

  auto cancel = std::make_shared<musicd::RequestCancel>();
  std::atomic<bool> finished{false};
  auto status = musicd::plugin::LuaCallStatus::Ok;
  std::string error;
  auto read_called = std::make_shared<std::atomic<bool>>(false);
  std::thread worker([&]() {
    status = invoke_callback(
        state, {}, 0,
        [read_called](sol::state_view, int, std::string &) {
          read_called->store(true);
          return true;
        },
        cancel, error);
    finished.store(true);
  });

  ASSERT_TRUE(wait_for_awaitable(module, "demo-id", 0));
  cancel->cancel(musicd::StopReason::ClientGone);
  worker.join();
  EXPECT_TRUE(finished.load());
  EXPECT_EQ(status, musicd::plugin::LuaCallStatus::Stopped);
  EXPECT_FALSE(read_called->load());

  // 取消后不再等待仍在挂起的 awaitable 才返回；让它完成并驱动 runner
  // 继续执行，验证下一次 await 被拒绝、结果不会被读取。
  module->awaitable_for("demo-id", 0)->complete();
  state->executor->post([] {});
  for (int i = 0; i < 200; ++i) {
    auto second = module->awaitable_for("demo-id", 1);
    if (second && second->cancelled()) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  // 第二次 await 在已取消状态下被拒绝并取消等待对象，不挂起。
  auto second = module->awaitable_for("demo-id", 1);
  ASSERT_NE(second, nullptr);
  EXPECT_TRUE(second->cancelled());
  EXPECT_FALSE(read_called->load());
}

TEST(PluginHostTest, CallLuaStopsWhenDeadlineExpires) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
host.set_callback(function()
  return host.wait_on_slot()
end)
)");
  auto module = std::make_shared<CallLuaModule>();
  PluginHost host(options_for(tree, {module}));
  auto loaded = host.load_all();
  ASSERT_TRUE(loaded.ok()) << (loaded.ok() ? "" : loaded.error().message);
  auto state = module->state_for("demo-id");
  ASSERT_NE(state, nullptr);

  auto cancel = std::make_shared<musicd::RequestCancel>(
      musicd::monotonic_ms() + 50);
  std::atomic<bool> finished{false};
  auto status = musicd::plugin::LuaCallStatus::Ok;
  std::string error;
  auto read_called = std::make_shared<std::atomic<bool>>(false);
  std::thread worker([&]() {
    status = invoke_callback(
        state, {}, 0,
        [read_called](sol::state_view, int, std::string &) {
          read_called->store(true);
          return true;
        },
        cancel, error);
    finished.store(true);
  });

  ASSERT_TRUE(wait_for_awaitable(module, "demo-id", 0));
  for (int i = 0; i < 200 && !finished.load(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  const bool finished_in_time = finished.load();
  EXPECT_TRUE(finished_in_time);
  if (!finished_in_time) {
    module->awaitable_for("demo-id", 0)->complete();
    state->executor->post([] {});
  }
  worker.join();

  EXPECT_EQ(status, musicd::plugin::LuaCallStatus::Stopped);
  EXPECT_EQ(error, "调用已取消");
  EXPECT_EQ(cancel->reason(), musicd::StopReason::Deadline);
  EXPECT_FALSE(read_called->load());

  module->awaitable_for("demo-id", 0)->complete();
  state->executor->post([] {});
}

TEST(PluginHostTest, CallLuaWakesAsStoppedWhenPluginCloses) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
host.set_callback(function()
  return host.wait_on_slot()
end)
)");
  auto module = std::make_shared<CallLuaModule>();
  PluginHost host(options_for(tree, {module}));
  auto loaded = host.load_all();
  ASSERT_TRUE(loaded.ok()) << (loaded.ok() ? "" : loaded.error().message);
  auto state = module->state_for("demo-id");
  ASSERT_NE(state, nullptr);

  std::atomic<bool> finished{false};
  auto status = musicd::plugin::LuaCallStatus::Ok;
  std::string error;
  std::thread worker([&]() {
    status = invoke_callback(
        state, {}, 0,
        [](sol::state_view, int, std::string &) { return true; }, {}, error);
    finished.store(true);
  });

  ASSERT_TRUE(wait_for_awaitable(module, "demo-id", 0));
  host.close();
  worker.join();

  EXPECT_TRUE(finished.load());
  EXPECT_EQ(status, musicd::plugin::LuaCallStatus::Stopped);
  EXPECT_EQ(error, "插件已关闭");
  auto awaitable = module->awaitable_for("demo-id", 0);
  ASSERT_NE(awaitable, nullptr);
  EXPECT_TRUE(awaitable->cancelled());
}

TEST(PluginHostTest, CallLuaReportsInvalidResultsAndLuaErrors) {
  TempTree tree;
  tree.add_plugin("01-read", "read-id", "host.set_callback(function() return 1 end)");
  tree.add_plugin("02-error", "error-id", R"(
host.set_callback(function()
  error("boom")
end)
)");
  auto module = std::make_shared<CallLuaModule>();
  PluginHost host(options_for(tree, {module}));
  auto loaded = host.load_all();
  ASSERT_TRUE(loaded.ok()) << (loaded.ok() ? "" : loaded.error().message);

  auto read_state = module->state_for("read-id");
  auto error_state = module->state_for("error-id");
  ASSERT_NE(read_state, nullptr);
  ASSERT_NE(error_state, nullptr);

  std::string error;
  const auto invalid_status = invoke_callback(
      read_state, {}, 0,
      [](sol::state_view, int, std::string &read_error) {
        read_error = "bad result";
        return false;
      },
      {}, error);
  EXPECT_EQ(invalid_status, musicd::plugin::LuaCallStatus::Error);
  EXPECT_EQ(error, "bad result");

  std::string lua_error;
  const auto error_status = invoke_callback(
      error_state, {}, 0,
      [](sol::state_view, int, std::string &) { return true; }, {}, lua_error);
  EXPECT_EQ(error_status, musicd::plugin::LuaCallStatus::Error);
  EXPECT_NE(lua_error.find("boom"), std::string::npos);

  auto empty_state = std::make_shared<CallState>();
  empty_state->executor = read_state->executor;
  std::string push_error;
  const auto push_status = invoke_callback(
      empty_state, {}, 0,
      [](sol::state_view, int, std::string &) { return true; }, {}, push_error);
  EXPECT_EQ(push_status, musicd::plugin::LuaCallStatus::Error);
  EXPECT_EQ(push_error, "Lua 回调不可用");
}


TEST(PluginHostTest, SetupSpawnBackgroundIsRejected) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
    local co, err = host.coroutine.spawn(function() end)
    if co ~= nil then return false, "spawn should fail in setup" end
    if type(err) ~= "table" then return false, "error should be a table" end
    if err.code ~= "invalid_state" then
      return false, "unexpected code: " .. tostring(err.code)
    end
    _G.setup_coroutine_checked = true
  )");

  PluginHost host(options_for(tree));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  EXPECT_EQ(result.value().plugins.size(), 1u);
}

TEST(PluginHostTest, BackgroundCoroutineRunsWithoutDeadlineAndCanSpawnNested) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
    host.set_callback(function(command)
      if command == "spawn" then
        local co, err = host.coroutine.spawn(function(ctx)
          if ctx.deadline_ms ~= nil then
            _G.bg_status = "bad-deadline"
            return
          end
          if ctx.cancelled() then
            _G.bg_status = "unexpected-cancelled"
            return
          end
          _G.bg_status = "ran"
        end)
        if co == nil then
          return "spawn-error:" .. tostring(err and err.code)
        end
        return "spawned"
      elseif command == "nested" then
        _G.bg_nested = "pending"
        local outer, outer_err = host.coroutine.spawn(function(ctx)
          local inner, inner_err = host.coroutine.spawn(function(ctx2)
            if ctx2.deadline_ms ~= nil then
              _G.bg_nested = "bad-deadline"
              return
            end
            _G.bg_nested = "nested-ok"
          end)
          if inner == nil then
            _G.bg_nested = "inner-error:" ..
                tostring(inner_err and inner_err.code)
          end
        end)
        if outer == nil then
          return "outer-error:" .. tostring(outer_err and outer_err.code)
        end
        return "nested-spawned"
      elseif command == "read" then
        return _G.bg_status or "pending"
      elseif command == "read_nested" then
        return _G.bg_nested or "pending"
      end
      return "unknown"
    end)
  )");
  auto module = std::make_shared<CallLuaModule>();
  PluginHost host(options_for(tree, {module}));
  auto loaded = host.load_all();
  ASSERT_TRUE(loaded.ok()) << (loaded.ok() ? "" : loaded.error().message);
  auto state = module->state_for("demo-id");
  ASSERT_NE(state, nullptr);

  EXPECT_EQ(invoke_string_command(state, "spawn"), "spawned");
  EXPECT_EQ(invoke_string_command(state, "read"), "ran");
  EXPECT_EQ(invoke_string_command(state, "nested"), "nested-spawned");
  EXPECT_EQ(invoke_string_command(state, "read_nested"), "nested-ok");
  host.close();
}

TEST(PluginHostTest, BackgroundCoroutineCancelBeforeStartDoesNotRun) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
    host.set_callback(function(command)
      if command == "spawn" then
        local co = host.coroutine.spawn(function()
          _G.bg_ran = "yes"
        end)
        if co == nil then return "spawn-error" end
        co:cancel()
        co:cancel()
        return "cancelled"
      elseif command == "read" then
        return tostring(_G.bg_ran)
      end
      return "unknown"
    end)
  )");
  auto module = std::make_shared<CallLuaModule>();
  PluginHost host(options_for(tree, {module}));
  auto loaded = host.load_all();
  ASSERT_TRUE(loaded.ok()) << (loaded.ok() ? "" : loaded.error().message);
  auto state = module->state_for("demo-id");
  ASSERT_NE(state, nullptr);

  EXPECT_EQ(invoke_string_command(state, "spawn"), "cancelled");
  EXPECT_EQ(invoke_string_command(state, "read"), "nil");
  host.close();
}

TEST(PluginHostTest, BackgroundCoroutineCancelWaitingWakesAndIsIdempotent) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
    host.set_callback(function(command)
      if command == "spawn" then
        _G.bg_cancel_state = "pending"
        _G.bg_cancel_handle = host.coroutine.spawn(function(ctx)
          local value, err = host.wait_on_slot()
          if ctx.cancelled() and value == nil and err == "cancelled" then
            _G.bg_cancel_state = "cancelled"
          else
            _G.bg_cancel_state = "unexpected:" .. tostring(value) .. ":" ..
                tostring(err) .. ":" .. tostring(ctx.cancelled())
          end
        end)
        if _G.bg_cancel_handle == nil then return "spawn-error" end
        return "spawned"
      elseif command == "cancel" then
        local ok1, err1 = pcall(function()
          _G.bg_cancel_handle:cancel()
        end)
        local ok2, err2 = pcall(function()
          _G.bg_cancel_handle:cancel()
        end)
        if not ok1 or not ok2 then
          return "cancel-error:" .. tostring(err1) .. ":" .. tostring(err2)
        end
        return "cancelled"
      elseif command == "state" then
        return _G.bg_cancel_state or "missing"
      end
      return "unknown"
    end)
  )");
  auto module = std::make_shared<CallLuaModule>();
  PluginHost host(options_for(tree, {module}));
  auto loaded = host.load_all();
  ASSERT_TRUE(loaded.ok()) << (loaded.ok() ? "" : loaded.error().message);
  auto state = module->state_for("demo-id");
  ASSERT_NE(state, nullptr);

  EXPECT_EQ(invoke_string_command(state, "spawn"), "spawned");
  ASSERT_TRUE(wait_for_awaitable(module, "demo-id", 0));
  EXPECT_EQ(invoke_string_command(state, "cancel"), "cancelled");

  std::string result = "pending";
  for (int i = 0; i < 100 && result != "cancelled"; ++i) {
    result = invoke_string_command(state, "state");
  }
  EXPECT_EQ(result, "cancelled");

  auto awaitable = module->awaitable_for("demo-id", 0);
  ASSERT_NE(awaitable, nullptr);
  EXPECT_TRUE(awaitable->cancelled());
  EXPECT_EQ(awaitable->cancels(), 1);
  host.close();
}

TEST(PluginHostTest, BackgroundCoroutineLimitIs32) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
    host.set_callback(function()
      local created = 0
      for i = 1, 32 do
        local co = host.coroutine.spawn(function()
          host.wait_on_slot()
        end)
        if co ~= nil then created = created + 1 end
      end
      local extra, err = host.coroutine.spawn(function() end)
      return created, tostring(extra == nil),
             tostring(err and err.code),
             tostring(err and err.retryable),
             tostring(err and err.message)
    end)
  )");
  auto module = std::make_shared<CallLuaModule>();
  PluginHost host(options_for(tree, {module}));
  auto loaded = host.load_all();
  ASSERT_TRUE(loaded.ok()) << (loaded.ok() ? "" : loaded.error().message);
  auto state = module->state_for("demo-id");
  ASSERT_NE(state, nullptr);

  std::int64_t created = -1;
  std::string extra_nil;
  std::string code;
  std::string retryable;
  std::string message;
  std::string error;
  const auto status = invoke_callback(
      state, {}, 0,
      [&](sol::state_view lua, int count, std::string &read_error) {
        if (count < 5) {
          read_error = "expected at least 5 results";
          return false;
        }
        auto L = lua.lua_state();
        created = sol::stack::get<std::int64_t>(L, 1);
        extra_nil = sol::stack::get<std::string>(L, 2);
        code = sol::stack::get<std::string>(L, 3);
        retryable = sol::stack::get<std::string>(L, 4);
        message = sol::stack::get<std::string>(L, 5);
        return true;
      },
      {}, error);
  host.close();

  EXPECT_EQ(status, musicd::plugin::LuaCallStatus::Ok) << error;
  EXPECT_EQ(created, 32);
  EXPECT_EQ(extra_nil, "true");
  EXPECT_EQ(code, "provider_unavailable");
  EXPECT_EQ(retryable, "true");
  EXPECT_NE(message.find("上限 32"), std::string::npos) << message;
}

TEST(PluginHostTest, BackgroundCoroutineUnhandledErrorIsLogged) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
    host.set_callback(function(command)
      if command == "spawn" then
        local co, err = host.coroutine.spawn(function()
          error("background boom marker")
        end)
        if co == nil then
          return "spawn-error:" .. tostring(err and err.code)
        end
        return "spawned"
      elseif command == "after" then
        return "after"
      end
      return "unknown"
    end)
  )");
  auto module = std::make_shared<CallLuaModule>();
  PluginHost host(options_for(tree, {module}));
  auto loaded = host.load_all();
  ASSERT_TRUE(loaded.ok()) << (loaded.ok() ? "" : loaded.error().message);
  auto state = module->state_for("demo-id");
  ASSERT_NE(state, nullptr);

  std::ostringstream captured;
  auto *old_buffer = std::cerr.rdbuf(captured.rdbuf());
  musicd::plugin::LuaCallStatus spawn_status =
      musicd::plugin::LuaCallStatus::Ok;
  musicd::plugin::LuaCallStatus after_status =
      musicd::plugin::LuaCallStatus::Ok;
  std::string spawn_error;
  std::string after_error;
  const std::string spawned = invoke_string_command(
      state, "spawn", &spawn_status, &spawn_error);
  const std::string after = invoke_string_command(
      state, "after", &after_status, &after_error);
  std::cerr.rdbuf(old_buffer);
  const std::string log_text = captured.str();
  host.close();

  EXPECT_EQ(spawn_status, musicd::plugin::LuaCallStatus::Ok) << spawn_error;
  EXPECT_EQ(after_status, musicd::plugin::LuaCallStatus::Ok) << after_error;
  EXPECT_EQ(spawned, "spawned");
  EXPECT_EQ(after, "after");
  EXPECT_NE(log_text.find("[plugin:demo-id] [error] 后台协程异常:"),
            std::string::npos) << log_text;
  EXPECT_NE(log_text.find("background boom marker"), std::string::npos)
      << log_text;
}

TEST(PluginHostTest, PluginCloseCancelsBackgroundCoroutines) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
    host.set_callback(function(command)
      if command == "spawn" then
        local co = host.coroutine.spawn(function(ctx)
          host.wait_on_slot()
        end)
        if co == nil then return "spawn-error" end
        return "spawned"
      end
      return "unknown"
    end)
  )");
  auto module = std::make_shared<CallLuaModule>();
  PluginHost host(options_for(tree, {module}));
  auto loaded = host.load_all();
  ASSERT_TRUE(loaded.ok()) << (loaded.ok() ? "" : loaded.error().message);
  auto state = module->state_for("demo-id");
  ASSERT_NE(state, nullptr);

  EXPECT_EQ(invoke_string_command(state, "spawn"), "spawned");
  ASSERT_TRUE(wait_for_awaitable(module, "demo-id", 0));
  auto awaitable = module->awaitable_for("demo-id", 0);
  ASSERT_NE(awaitable, nullptr);
  host.close();
  EXPECT_TRUE(awaitable->cancelled());
}
