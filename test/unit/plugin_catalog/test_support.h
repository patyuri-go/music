// 目录回调冒烟测试与压力测试共用的夹具和 Lua 插件脚本。
//
// 每个目录回调会先创建两个 HTTP 请求句柄，再依次 await，用响应内容
// 组装合法返回值，从而验证目录回调内 await 与完整转换链路。

#ifndef MUSICD_TEST_PLUGIN_CATALOG_TEST_SUPPORT_H
#define MUSICD_TEST_PLUGIN_CATALOG_TEST_SUPPORT_H

#include "media/library.h"
#include "media/registry.h"
#include "net/http_transport.h"
#include "plugin/http/http_module.h"
#include "plugin/media/media_library_module.h"
#include "plugin/plugin_host.h"

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace plugin_catalog_test {

namespace fs = std::filesystem;

inline constexpr const char kLibraryId[] = "lua-catalog";
inline constexpr const char kHttpBody[] = "catalog-ok";

// 每个用例独立的临时插件目录。
class TempTree {
public:
  TempTree() {
    static std::atomic<int> counter{0};
    path_ = fs::temp_directory_path() /
            ("musicd_plugin_catalog_test_" + std::to_string(::getpid()) + "_" +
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

// 立即返回固定响应的假传输层，只统计请求次数。
class CountingTransport final : public http_client::HttpTransport {
public:
  explicit CountingTransport(
      std::shared_ptr<std::atomic<std::uint64_t>> requests)
      : requests_(std::move(requests)) {}

  http_client::Response request(
      const std::string &, const std::string &,
      const std::vector<std::string> &, const std::string &,
      const musicd::CancelHook &, std::int64_t = 0) override {
    requests_->fetch_add(1, std::memory_order_relaxed);
    http_client::Response response;
    response.status = 200;
    response.body = kHttpBody;
    return response;
  }

private:
  std::shared_ptr<std::atomic<std::uint64_t>> requests_;
};

inline constexpr const char kCatalogPluginSource[] = R"(
local host_api

local function make_ref(kind, id)
  return { library_id = "lua-catalog", entity_type = kind, entity_id = id }
end

local function check_ctx(ctx)
  if type(ctx) ~= "table" then
    error("ctx 不是表")
  end
  if ctx.locale ~= "zh-CN" then
    error("ctx.locale 不匹配")
  end
  if type(ctx.deadline_ms) ~= "number" or ctx.deadline_ms <= 0 then
    error("ctx.deadline_ms 缺失")
  end
  if ctx.cancelled() then
    error("ctx 不应处于取消状态")
  end
end

local function page_tag(page)
  if type(page) ~= "table" then
    error("page 不是表")
  end
  if type(page.limit) ~= "number" or type(page.offset) ~= "number" then
    error("page 字段不完整")
  end
  return tostring(page.cursor or "-") .. ":" ..
         tostring(page.limit) .. ":" .. tostring(page.offset)
end

-- 先启动两个请求，再等待结果；调用方按顺序使用两次 await。
local function http_pair(tag)
  local first = host_api.http.request{ url = "https://example.test/" .. tag .. "/1" }
  local second = host_api.http.request{ url = "https://example.test/" .. tag .. "/2" }

  local first_resp, first_err = first:await()
  if first_err ~= nil then
    return nil, "first request failed: " .. tostring(first_err)
  end
  if first_resp == nil or first_resp.status ~= 200 then
    return nil, "first request returned invalid response"
  end

  local second_resp, second_err = second:await()
  if second_err ~= nil then
    return nil, "second request failed: " .. tostring(second_err)
  end
  if second_resp == nil or second_resp.status ~= 200 then
    return nil, "second request returned invalid response"
  end
  return first_resp.body .. "+" .. second_resp.body
end

local function provider_error(message)
  return nil, { code = host_api.enums.error_code.provider_unavailable, message = message }
end

local function get_tracks(refs, ctx)
  check_ctx(ctx)
  local value, err = http_pair("tracks")
  if value == nil then
    return provider_error(err)
  end
  local out = {}
  for i, r in ipairs(refs) do
    out[i] = {
      track = {
        ref = r,
        title = "track:" .. r.entity_id .. ":" .. value,
        duration_ms = 4200,
        track_no = i,
        playable = true,
        genres = { "test-genre" },
        artists = {
          { ref = make_ref(host_api.enums.entity_type.artist, "a-" .. r.entity_id), name = "Artist " .. r.entity_id },
        },
        album = {
          ref = make_ref(host_api.enums.entity_type.album, "album-1"),
          title = "Album 1",
        },
      },
    }
  end
  return out
end

local function get_album(ref, ctx)
  check_ctx(ctx)
  local value, err = http_pair(host_api.enums.entity_type.album)
  if value == nil then
    return provider_error(err)
  end
  return {
    ref = ref,
    title = "album:" .. ref.entity_id .. ":" .. value,
    year = 2024,
    genres = { "test-album" },
    artists = {
      { ref = make_ref(host_api.enums.entity_type.album_artist, "aa-" .. ref.entity_id), name = "Album Artist" },
    },
  }
end

local function get_artist(ref, ctx)
  check_ctx(ctx)
  local value, err = http_pair(host_api.enums.entity_type.artist)
  if value == nil then
    return provider_error(err)
  end
  return {
    ref = ref,
    name = "artist:" .. ref.entity_id .. ":" .. value,
    sort_name = "sorted-" .. ref.entity_id,
  }
end

local function list_album_tracks(ref, page, ctx)
  check_ctx(ctx)
  local tag = page_tag(page)
  local value, err = http_pair("album-tracks")
  if value == nil then
    return provider_error(err)
  end
  return {
    items = {
      {
        ref = make_ref(host_api.enums.entity_type.track, "track-from-" .. ref.entity_id),
        title = "album-tracks:" .. tag .. ":" .. value,
        playable = true,
      },
    },
    next_cursor = "cursor-next",
    has_more = true,
  }
end

local function list_artist_albums(ref, page, ctx)
  check_ctx(ctx)
  local tag = page_tag(page)
  local value, err = http_pair("artist-albums")
  if value == nil then
    return provider_error(err)
  end
  return {
    items = {
      {
        ref = make_ref(host_api.enums.entity_type.album, "album-from-" .. ref.entity_id),
        title = "artist-albums:" .. tag .. ":" .. value,
      },
    },
    next_cursor = "albums-next",
    has_more = true,
  }
end

function setup(host, settings)
  host_api = host
  local ok, err = host.register_library({
    id = "lua-catalog",
    display_name = "Lua Catalog",
    priorities = { metadata = 5 },
    capabilities = { host_api.enums.capability_id.catalog_read },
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

// 一次调用用的上下文：有效 deadline、固定 locale 与未取消状态。
inline media_library::CallContext make_context() {
  media_library::CallContext ctx;
  ctx.cancel = std::make_shared<media_library::RequestCancel>(
      media_library::monotonic_ms() + 600000);
  ctx.locale = "zh-CN";
  return ctx;
}

// 启动真实 PluginHost + MediaLibraryModule + HttpModule 的测试夹具。
class CatalogFixture {
public:
  CatalogFixture()
      : registry_(media_library::make_library_registry()),
        requests_(std::make_shared<std::atomic<std::uint64_t>>(0)) {
    tree_.add_plugin("catalog", kCatalogPluginSource);

    musicd::plugin::HttpModule::Options http_options;
    http_options.transport_factory =
        [requests = requests_](const http_client::Url &) {
          return std::make_unique<CountingTransport>(requests);
        };

    musicd::plugin::PluginHostOptions options;
    options.plugins_dir = tree_.path();
    options.modules.push_back(
        std::make_shared<musicd::plugin::MediaLibraryModule>(registry_));
    options.modules.push_back(std::make_shared<musicd::plugin::HttpModule>(
        std::move(http_options)));
    host_ = std::make_unique<musicd::plugin::PluginHost>(std::move(options));
  }

  ~CatalogFixture() {
    if (host_) {
      host_->close();
    }
  }

  CatalogFixture(const CatalogFixture &) = delete;
  CatalogFixture &operator=(const CatalogFixture &) = delete;

  bool start(std::string &error) {
    auto loaded = host_->load_all();
    if (!loaded.ok()) {
      error = loaded.error().message;
      return false;
    }
    if (!loaded.value().errors.empty()) {
      error = loaded.value().errors.front();
      return false;
    }

    library_ = registry_->library(kLibraryId);
    if (!library_) {
      error = "目录插件未注册媒体库";
      return false;
    }
    auto reader = library_->capability<media_library::CatalogReader>();
    if (!reader.has_value()) {
      error = "媒体库缺少 CatalogReader 能力";
      return false;
    }
    reader_ = &reader->get();
    return true;
  }

  musicd::plugin::PluginHost &host() { return *host_; }
  media_library::LibraryRegistry &registry() { return *registry_; }
  media_library::CatalogReader &reader() { return *reader_; }
  std::uint64_t request_count() const {
    return requests_->load(std::memory_order_relaxed);
  }

private:
  TempTree tree_;
  std::shared_ptr<media_library::LibraryRegistry> registry_;
  std::shared_ptr<std::atomic<std::uint64_t>> requests_;
  std::unique_ptr<musicd::plugin::PluginHost> host_;
  std::shared_ptr<media_library::Library> library_;
  media_library::CatalogReader *reader_ = nullptr;
};

} // namespace plugin_catalog_test

#endif // MUSICD_TEST_PLUGIN_CATALOG_TEST_SUPPORT_H
