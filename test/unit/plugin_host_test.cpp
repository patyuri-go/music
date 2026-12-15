// 通用 Lua 插件宿主的单元测试。
//
// 每个用例在系统临时目录下自建插件树，只验证宿主自身契约：目录扫描、
// manifest/settings 校验、沙箱、setup 生命周期、失败隔离与扩展模块顺序。
// 不访问网络、不读 config.json、不涉及任何媒体库类型。

#include "plugin/plugin_host.h"

#include <gtest/gtest.h>

#include <unistd.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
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
    if (ctx.lua == nullptr || ctx.host_table_ref < 0 || !ctx.executor ||
        !ctx.executor->alive()) {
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
      "require", "package", "io", "os", "debug", "coroutine",
    }
    for _, name in ipairs(forbidden) do
      if _G[name] ~= nil then return false, "forbidden global leaked: " .. name end
    end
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
