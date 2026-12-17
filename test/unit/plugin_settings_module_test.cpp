// host.settings 扩展模块的单元测试。
//
// 插件树在临时目录中自建，只验证宿主注入的 settings 读写语义：
// 任意 JSON 值、内存副本隔离、整体替换落盘、失败不改内存/磁盘。

#include "plugin/plugin_host.h"
#include "plugin/settings/settings_module.h"

#include "core/json_util.h"

#include <gtest/gtest.h>

#include <unistd.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>

namespace {

namespace fs = std::filesystem;

using musicd::plugin::PluginHost;
using musicd::plugin::PluginHostOptions;
using musicd::plugin::SettingsModule;

class TempTree {
public:
  TempTree() {
    static std::atomic<int> counter{0};
    path_ = fs::temp_directory_path() /
            ("musicd_plugin_settings_test_" + std::to_string(::getpid()) + "_" +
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

PluginHostOptions options_for(const TempTree &tree) {
  PluginHostOptions options;
  options.plugins_dir = tree.path();
  options.fail_if_all_failed = false;
  options.modules.push_back(std::make_shared<SettingsModule>());
  return options;
}

std::string read_file(const fs::path &path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return {};
  }
  std::ostringstream out;
  out << in.rdbuf();
  return out.str();
}

Json::Value read_json(const fs::path &path) {
  const auto parsed = ::json_util::parse(read_file(path));
  if (!parsed) {
    return Json::Value();
  }
  return *parsed;
}

TEST(PluginSettingsModuleTest, ReadReturnsFreshCopyOfInitialSettings) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
    if type(host.settings) ~= "table" then return false, "missing host.settings" end
    if type(host.settings.read) ~= "function" then return false, "missing read" end
    if type(host.settings.write) ~= "function" then return false, "missing write" end
    local first = host.settings.read()
    if type(first) ~= "table" then return false, "read did not return table" end
    if first.a ~= 1 or first.nested.x ~= "y" then return false, "unexpected initial value" end
    first.a = 99
    first.nested.x = "changed"
    local second = host.settings.read()
    if second.a ~= 1 or second.nested.x ~= "y" then
      return false, "read did not return an isolated copy"
    end
    local from_setup = settings
    if from_setup.a ~= 1 then return false, "setup settings diverged" end
  )",
                  R"({"a": 1, "nested": {"x": "y"}})");

  PluginHost host(options_for(tree));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  EXPECT_EQ(result.value().plugins.size(), 1u);
  EXPECT_TRUE(result.value().errors.empty());
}

TEST(PluginSettingsModuleTest, ReadAndSetupSupportAnyJsonTopLevel) {
  TempTree tree;
  tree.add_plugin("array", "plugin-array", R"(
    local v = host.settings.read()
    if type(v) ~= "table" or #v ~= 3 then return false, "bad array" end
    if v[1] ~= 1 or v[2] ~= "two" or v[3].k ~= true then return false, "bad array contents" end
    if settings[2] ~= "two" then return false, "setup did not receive array" end
  )",
                  R"([1, "two", {"k": true}])");
  tree.add_plugin("string", "plugin-string", R"(
    if host.settings.read() ~= "hello" then return false, "bad string" end
    if settings ~= "hello" then return false, "setup did not receive string" end
  )",
                  R"("hello")");
  tree.add_plugin("number", "plugin-number", R"(
    if host.settings.read() ~= 42 then return false, "bad number" end
    if settings ~= 42 then return false, "setup did not receive number" end
  )",
                  "42");
  tree.add_plugin("null", "plugin-null", R"(
    local v, err = host.settings.read()
    if v ~= nil or err ~= nil then return false, "null should read as nil without error" end
    if settings ~= nil then return false, "setup did not receive nil" end
  )",
                  "null");
  tree.add_plugin("boolean", "plugin-boolean", R"(
    if host.settings.read() ~= false then return false, "bad boolean" end
    if settings ~= false then return false, "setup did not receive boolean" end
  )",
                  "false");

  PluginHost host(options_for(tree));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  EXPECT_EQ(result.value().plugins.size(), 5u);
  EXPECT_TRUE(result.value().errors.empty());
}

TEST(PluginSettingsModuleTest, WriteReplacesWholeDocumentAndPersists) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
    local ok, err = host.settings.write({replaced = true, list = {1, 2, 3}})
    if ok ~= true then return false, "write failed: " .. tostring(err and err.message) end
    local v = host.settings.read()
    if v.old ~= nil or v.keep ~= nil then return false, "old fields survived" end
    if v.replaced ~= true or v.list[3] ~= 3 then return false, "new value missing" end
  )",
                  R"({"old": 1, "keep": 2})");

  PluginHost host(options_for(tree));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  ASSERT_EQ(result.value().plugins.size(), 1u);

  const Json::Value on_disk =
      read_json(tree.path() / "demo" / "settings.json");
  EXPECT_TRUE(on_disk.isObject());
  EXPECT_FALSE(on_disk.isMember("old"));
  EXPECT_FALSE(on_disk.isMember("keep"));
  EXPECT_TRUE(on_disk["replaced"].asBool());
  ASSERT_TRUE(on_disk["list"].isArray());
  EXPECT_EQ(on_disk["list"].size(), 3u);
  EXPECT_EQ(on_disk["list"][2].asInt(), 3);

  host.close();
  const Json::Value after_close =
      read_json(tree.path() / "demo" / "settings.json");
  EXPECT_EQ(after_close, on_disk);
}

TEST(PluginSettingsModuleTest, WriteAcceptsArbitraryJsonValuesIncludingNil) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
    local oks = host.settings.write("text")
    if oks ~= true then return false, "write string failed" end
    if host.settings.read() ~= "text" then return false, "read string mismatch" end

    if host.settings.write(42) ~= true then return false, "write number failed" end
    if host.settings.read() ~= 42 then return false, "read number mismatch" end

    if host.settings.write(false) ~= true then return false, "write boolean failed" end
    if host.settings.read() ~= false then return false, "read boolean mismatch" end

    if host.settings.write({1, 2}) ~= true then return false, "write array failed" end
    local arr = host.settings.read()
    if arr[1] ~= 1 or arr[2] ~= 2 then return false, "read array mismatch" end

    if host.settings.write(nil) ~= true then return false, "write nil failed" end
    local v, err = host.settings.read()
    if v ~= nil or err ~= nil then return false, "read after nil write mismatch" end
  )");

  PluginHost host(options_for(tree));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  ASSERT_EQ(result.value().plugins.size(), 1u);
  host.close();

  const std::string text =
      read_file(tree.path() / "demo" / "settings.json");
  EXPECT_EQ(text, "null");
}

TEST(PluginSettingsModuleTest, InvalidWritesKeepMemoryAndDisk) {
  TempTree tree;
  const std::string initial = R"({"stable": true})";
  tree.add_plugin("demo", "demo-id", R"(
    local ok1, err1 = host.settings.write({fn = function() end})
    if ok1 ~= nil then return false, "function value should fail" end
    if type(err1) ~= "table" or err1.code ~= host.enums.error_code.invalid_request or
       err1.retryable ~= false or type(err1.message) ~= "string" or err1.message == "" then
      return false, "bad error for function value"
    end

    local loop = {}
    loop.self = loop
    local ok2, err2 = host.settings.write(loop)
    if ok2 ~= nil or type(err2) ~= "table" or err2.code ~= host.enums.error_code.invalid_request then
      return false, "cycle should fail with invalid_request"
    end

    local ok3, err3 = host.settings.write()
    if ok3 ~= nil or type(err3) ~= "table" or err3.code ~= host.enums.error_code.invalid_request or
       err3.retryable ~= false then
      return false, "missing argument should fail with invalid_request"
    end

    local big = string.rep("a", 1048576)
    local ok4, err4 = host.settings.write(big)
    if ok4 ~= nil or type(err4) ~= "table" or err4.code ~= host.enums.error_code.invalid_request then
      return false, "oversize value should fail with invalid_request"
    end

    local v = host.settings.read()
    if type(v) ~= "table" or v.stable ~= true then return false, "memory changed after failed writes" end
  )",
                  initial);

  PluginHost host(options_for(tree));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  ASSERT_EQ(result.value().plugins.size(), 1u);
  EXPECT_EQ(read_file(tree.path() / "demo" / "settings.json"), initial);
}

TEST(PluginSettingsModuleTest, IoFailureReturnsInternalAndKeepsMemory) {
  TempTree tree;
  tree.add_plugin("demo", "demo-id", R"(
    local ok, err = host.settings.write({a = 1})
    if ok ~= nil then return false, "write should fail when temp path is a directory" end
    if type(err) ~= "table" or err.code ~= host.enums.error_code.internal or err.retryable ~= false or
       type(err.message) ~= "string" or err.message == "" then
      return false, "bad error for io failure"
    end
    local v = host.settings.read()
    if type(v) ~= "table" or v.a ~= nil then return false, "memory changed on io failure" end
  )");
  std::error_code ec;
  fs::create_directories(tree.path() / "demo" / "settings.json.tmp", ec);
  ASSERT_FALSE(ec);

  PluginHost host(options_for(tree));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  ASSERT_EQ(result.value().plugins.size(), 1u);
  EXPECT_FALSE(fs::exists(tree.path() / "demo" / "settings.json"));
}

TEST(PluginSettingsModuleTest, PluginsHaveIsolatedSettingsFiles) {
  TempTree tree;
  tree.add_plugin("alpha", "plugin-alpha", R"(
    local v = host.settings.read()
    if v.who ~= "a" then return false, "alpha read mismatch" end
    local ok = host.settings.write({who = "a2", only = "alpha"})
    if ok ~= true then return false, "alpha write failed" end
  )",
                  R"({"who": "a"})");
  tree.add_plugin("beta", "plugin-beta", R"(
    local v = host.settings.read()
    if v.who ~= "b" then return false, "beta read mismatch" end
    local ok = host.settings.write({who = "b2", only = "beta"})
    if ok ~= true then return false, "beta write failed" end
  )",
                  R"({"who": "b"})");

  PluginHost host(options_for(tree));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  ASSERT_EQ(result.value().plugins.size(), 2u);

  const Json::Value alpha =
      read_json(tree.path() / "alpha" / "settings.json");
  EXPECT_EQ(alpha["who"].asString(), "a2");
  EXPECT_EQ(alpha["only"].asString(), "alpha");
  const Json::Value beta = read_json(tree.path() / "beta" / "settings.json");
  EXPECT_EQ(beta["who"].asString(), "b2");
  EXPECT_EQ(beta["only"].asString(), "beta");
}

} // namespace
