// 主程序启动路径上的插件集成测试。
//
// 使用真实的 MediaLibraryModule、HttpModule 和独立 LibraryRegistry，
// 验证同一个插件能同时拿到 host.http 与 host.register_library；不启动
// MediaRuntime、Drogon 或真实 HTTP 传输。

#include "media/library.h"
#include "media/library_priority.h"
#include "media/registry.h"
#include "plugin/http/http_module.h"
#include "plugin/media/media_library_module.h"
#include "plugin/plugin_host.h"

#include <gtest/gtest.h>

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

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
    priorities = { metadata = 3 },
    capabilities = { host.enums.capability_id.catalog_read },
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

// 立即返回固定响应，但先短暂阻塞，模拟真实传输的工作线程。
class DelayedTransport final : public http_client::HttpTransport {
public:
  explicit DelayedTransport(std::shared_ptr<std::atomic<int>> requests)
      : requests_(std::move(requests)) {}

  http_client::Response request(
      const std::string &, const std::string &,
      const std::vector<std::string> &, const std::string &,
      const musicd::CancelHook &, std::int64_t = 0) override {
    requests_->fetch_add(1);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    http_client::Response response;
    response.status = 200;
    response.body = "track-42";
    return response;
  }

private:
  std::shared_ptr<std::atomic<int>> requests_;
};

const char *kAwaitCatalogSource = R"(
local host_api
local function get_tracks(refs, ctx)
  local resp, err = host_api.http.request{
    url = "https://example.test/tracks",
  }:await()
  if err ~= nil then
    return nil, { code = host_api.enums.error_code.provider_unavailable, message = "http failed" }
  end
  local out = {}
  for i, ref in ipairs(refs) do
    out[i] = { track = { ref = ref, title = resp.body } }
  end
  return out
end
local function no_result(ref, ctx) return nil end
local function list_empty(ref, page, ctx) return { items = {} } end

function setup(host, settings)
  host_api = host
  local ok, err = host.register_library({
    id = "lua-await",
    capabilities = { host_api.enums.capability_id.catalog_read },
    get_tracks = get_tracks,
    get_album = no_result,
    get_artist = no_result,
    list_album_tracks = list_empty,
    list_artist_albums = list_empty,
  })
  if not ok then
    return false, tostring(err)
  end
end
)";

} // namespace

TEST(PluginStartupIntegrationTest, InjectsHttpAndRegistersMediaLibrary) {
  TempTree tree;
  tree.add_plugin("demo", kPluginSource);

  auto registry = media_library::make_library_registry();
  ASSERT_TRUE(registry != nullptr);

  auto priorities = std::make_shared<media_library::LibraryPriorityTable>();
  PluginHostOptions options;
  options.plugins_dir = tree.path();
  options.modules.push_back(
      std::make_shared<MediaLibraryModule>(registry, priorities));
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
  EXPECT_TRUE(registration->enabled);
  EXPECT_EQ(priorities->value("metadata", "lua-integration"), 3);

  const auto capabilities = registry->capabilities("lua-integration");
  ASSERT_TRUE(capabilities.has_value());
  EXPECT_TRUE(capabilities->supports(CapabilityId::CatalogRead));

  host.close();
  EXPECT_TRUE(registry->list().empty());
}

TEST(PluginStartupIntegrationTest, CatalogCallbackCanAwaitHttpRequest) {
  TempTree tree;
  tree.add_plugin("await", kAwaitCatalogSource);

  auto registry = media_library::make_library_registry();
  auto requests = std::make_shared<std::atomic<int>>(0);
  musicd::plugin::HttpModule::Options http_options;
  http_options.transport_factory =
      [requests](const http_client::Url &) {
        return std::make_unique<DelayedTransport>(requests);
      };

  PluginHostOptions options;
  options.plugins_dir = tree.path();
  options.modules.push_back(std::make_shared<MediaLibraryModule>(registry));
  options.modules.push_back(
      std::make_shared<HttpModule>(std::move(http_options)));

  PluginHost host(std::move(options));
  auto loaded = host.load_all();
  ASSERT_TRUE(loaded.ok()) << (loaded.ok() ? "" : loaded.error().message);
  ASSERT_TRUE(loaded.value().errors.empty());

  auto library = registry->library("lua-await");
  ASSERT_NE(library, nullptr);
  auto reader = library->capability<media_library::CatalogReader>();
  ASSERT_TRUE(reader.has_value());

  media_library::CallContext ctx;
  ctx.cancel = std::make_shared<media_library::RequestCancel>();
  const media_library::TrackRef ref{
      "lua-await", media_library::EntityType::Track, "1"};
  auto batch = reader->get().get_tracks({ref}, ctx);
  ASSERT_TRUE(batch.ok()) << batch.error().message;
  ASSERT_EQ(batch.value().size(), 1u);
  ASSERT_TRUE(batch.value()[0].ok());
  EXPECT_EQ(batch.value()[0].value().title, "track-42");
  EXPECT_EQ(requests->load(), 1);

  host.close();
  EXPECT_TRUE(registry->list().empty());
}
