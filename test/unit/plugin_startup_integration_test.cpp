// 主程序启动路径上的插件集成测试。
//
// 使用真实的 MediaLibraryModule、HttpModule 和独立 LibraryRegistry，
// 验证同一个插件能同时拿到 host.http 与 host.register_library；不启动
// MediaRuntime、Drogon 或真实 HTTP 传输。

#include "media/registry.h"
#include "plugin/http/http_module.h"
#include "plugin/media/media_library_module.h"
#include "plugin/plugin_host.h"

#include <gtest/gtest.h>

#include <unistd.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>

namespace {

namespace fs = std::filesystem;

using media_library::CapabilityId;
using media_library::LibraryRegistry;
using media_library::PlatformKind;
using musicd::plugin::HttpModule;
using musicd::plugin::MediaLibraryModule;
using musicd::plugin::PluginHost;
using musicd::plugin::PluginHostOptions;

class TempTree {
public:
  TempTree() {
    static std::atomic<int> counter{0};
    path_ = fs::temp_directory_path() /
            ("musicd_plugin_startup_test_" + std::to_string(::getpid()) + "_" +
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

  void add_plugin(const std::string &id, const std::string &source) const {
    const fs::path directory = path_ / id;
    std::error_code ec;
    fs::create_directories(directory, ec);

    std::ofstream manifest(directory / "manifest.json",
                           std::ios::binary | std::ios::trunc);
    manifest << R"({"id": ")" << id << R"(", "entry": "main.lua"})";
    manifest.close();
    if (!manifest) {
      throw std::runtime_error("无法写入 manifest.json");
    }

    std::ofstream entry(directory / "main.lua",
                        std::ios::binary | std::ios::trunc);
    entry << source;
    entry.close();
    if (!entry) {
      throw std::runtime_error("无法写入 main.lua");
    }
  }

private:
  fs::path path_;
};

const char *kPluginSource = R"(
local function get_tracks(refs, ctx) return {} end
local function get_album(ref, ctx) return nil end
local function get_artist(ref, ctx) return nil end
local function list_album_tracks(ref, page, ctx) return nil end
local function list_artist_albums(ref, page, ctx) return nil end

function setup(host, settings)
  if type(host.http) ~= "table" then
    return false, "host.http 缺失"
  end
  if type(host.http.request) ~= "function" then
    return false, "host.http.request 缺失"
  end

  local ok, err = host.register_library({
    id = "lua-integration",
    display_name = "Lua Integration",
    priority = 3,
    capabilities = { "catalog_read" },
    get_tracks = get_tracks,
    get_album = get_album,
    get_artist = get_artist,
    list_album_tracks = list_album_tracks,
    list_artist_albums = list_artist_albums,
  })
  if not ok then
    return false, tostring(err)
  end
  return true
end
)";

} // namespace

TEST(PluginStartupIntegrationTest, InjectsHttpAndRegistersMediaLibrary) {
  TempTree tree;
  tree.add_plugin("demo", kPluginSource);

  auto registry = media_library::make_library_registry();
  ASSERT_TRUE(registry != nullptr);

  PluginHostOptions options;
  options.plugins_dir = tree.path();
  options.modules.push_back(std::make_shared<MediaLibraryModule>(registry));
  options.modules.push_back(std::make_shared<HttpModule>());

  PluginHost host(std::move(options));
  auto loaded = host.load_all();

  ASSERT_TRUE(loaded.ok()) << (loaded.ok() ? "" : loaded.error().message);
  EXPECT_TRUE(loaded.value().errors.empty());
  ASSERT_EQ(loaded.value().plugins.size(), 1u);
  EXPECT_EQ(loaded.value().plugins[0].id, "demo");

  const auto registration = registry->find("lua-integration");
  ASSERT_TRUE(registration.has_value());
  EXPECT_EQ(registration->display_name, "Lua Integration");
  EXPECT_EQ(registration->platform, PlatformKind::Lua);
  EXPECT_EQ(registration->priority, 3);
  EXPECT_TRUE(registration->enabled);

  const auto capabilities = registry->capabilities("lua-integration");
  ASSERT_TRUE(capabilities.has_value());
  EXPECT_TRUE(capabilities->supports(CapabilityId::CatalogRead));

  host.close();
  EXPECT_TRUE(registry->list().empty());
}
