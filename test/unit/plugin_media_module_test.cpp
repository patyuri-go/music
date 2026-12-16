// 媒体库扩展模块的单元测试。
//
// 用真实的 LibraryRegistry 与临时插件树验证：
// - host.register_library 的校验规则（id、能力、五个回调）；
// - setup 暂存、commit 注册、失败回滚；
// - LuaLibrary 的身份与 CatalogReader 回调调用/类型转换/错误映射。

#include "media/library.h"
#include "media/registry.h"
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
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;

using media_library::CapabilityId;
using media_library::CapabilitySet;
using media_library::CatalogReader;
using media_library::ErrorCode;
using media_library::Library;
using media_library::LibraryIdentity;
using media_library::LibraryRegistration;
using media_library::LibraryRegistry;
using media_library::PlatformKind;
using musicd::plugin::MediaLibraryModule;
using musicd::plugin::PluginHost;
using musicd::plugin::PluginHostOptions;
using musicd::plugin::PluginHostModule;

class TempTree {
public:
  TempTree() {
    static std::atomic<int> counter{0};
    path_ = fs::temp_directory_path() /
            ("musicd_plugin_media_test_" + std::to_string(::getpid()) + "_" +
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
                  const std::string &source) const {
    write(fs::path(directory) / "manifest.json",
          R"({"id": ")" + id + R"(", "entry": "main.lua"})");
    write(fs::path(directory) / "main.lua", source);
  }

private:
  fs::path path_;
};

// 每个用例的一段桥接代码：五个回调函数是独立 local，方便组装表格。
const char *kCatalogFunctions = R"(
local function get_tracks(refs, ctx) return {} end
local function get_album(ref, ctx) return nil end
local function get_artist(ref, ctx) return nil end
local function list_album_tracks(ref, page, ctx) return nil end
local function list_artist_albums(ref, page, ctx) return nil end
)";

std::string catalog_plugin(const std::string &setup_body) {
  return std::string(kCatalogFunctions) + "function setup(host, settings)\n" +
         setup_body + "\nend\n";
}

// 注册一个合法的 catalog_read 库；id 可覆盖。
std::string register_catalog_body(const std::string &id = "lua-demo") {
  return R"(
  local ok, err = host.register_library({
    id = ")" +
         id + R"(",
    display_name = "Lua Demo",
    priority = 7,
    capabilities = { "catalog_read" },
    get_tracks = get_tracks,
    get_album = get_album,
    get_artist = get_artist,
    list_album_tracks = list_album_tracks,
    list_artist_albums = list_artist_albums,
  })
  if not ok then return false, tostring(err) end
)";
}

// 注册表预置项需要一个 Library 实例；这里只实现注册表会读的接口。
class FakeLibrary final : public Library {
public:
  explicit FakeLibrary(std::string id) : id_(std::move(id)) {}

  LibraryIdentity identity() const override {
    return LibraryIdentity{id_, id_, "local"};
  }
  CapabilitySet capabilities() const override { return {}; }
  void close() noexcept override {}

private:
  std::string id_;
};

LibraryRegistration registration_for(const std::string &id,
                                     const std::string &display_name) {
  LibraryRegistration registration;
  registration.library_id = id;
  registration.display_name = display_name;
  registration.platform = PlatformKind::Local;
  return registration;
}

PluginHostOptions host_options(
    const TempTree &tree,
    const std::shared_ptr<media_library::LibraryRegistry> &registry) {
  PluginHostOptions options;
  options.plugins_dir = tree.path();
  options.modules.push_back(std::make_shared<MediaLibraryModule>(registry));
  return options;
}

bool has_error_containing(const musicd::plugin::LoadResult &result,
                          const std::string &text) {
  for (const auto &error : result.errors) {
    if (error.find(text) != std::string::npos) {
      return true;
    }
  }
  return false;
}

} // namespace

TEST(PluginMediaModuleTest, RegistersCatalogLibraryAtCommit) {
  TempTree tree;
  tree.add_plugin("demo", "demo", catalog_plugin(register_catalog_body()));
  auto registry = media_library::make_library_registry();

  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  ASSERT_EQ(result.value().plugins.size(), 1u);

  const auto registration = registry->find("lua-demo");
  ASSERT_TRUE(registration.has_value());
  EXPECT_EQ(registration->display_name, "Lua Demo");
  EXPECT_EQ(registration->platform, PlatformKind::Lua);
  EXPECT_EQ(registration->priority, 7);
  EXPECT_TRUE(registration->enabled);

  auto capabilities = registry->capabilities("lua-demo");
  ASSERT_TRUE(capabilities.has_value());
  EXPECT_TRUE(capabilities->supports(CapabilityId::CatalogRead));

  auto library = registry->library("lua-demo");
  ASSERT_TRUE(library != nullptr);
  EXPECT_EQ(library->identity().library_id, "lua-demo");
  EXPECT_EQ(library->identity().display_name, "Lua Demo");
  EXPECT_EQ(library->identity().platform, "lua");

  host.close();
}

TEST(PluginMediaModuleTest, CloseRemovesRegisteredLibraries) {
  TempTree tree;
  tree.add_plugin("demo", "demo", catalog_plugin(register_catalog_body()));
  auto registry = media_library::make_library_registry();

  {
    PluginHost host(host_options(tree, registry));
    auto result = host.load_all();
    ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
    ASSERT_TRUE(registry->find("lua-demo").has_value());
  }

  EXPECT_TRUE(registry->list().empty());
}

TEST(PluginMediaModuleTest, CatalogReaderCallsAllFiveCallbacksAndConverts) {
  TempTree tree;
  tree.add_plugin("demo", "demo", catalog_plugin(R"(
  local lib = "lua-demo"
  local function ref(kind, id)
    return { library_id = lib, entity_type = kind, entity_id = id }
  end
  function get_tracks(refs, ctx)
    if ctx.locale ~= "zh-CN" then error("bad locale") end
    if ctx.cancelled() then error("unexpected cancel") end
    local out = {}
    for i, r in ipairs(refs) do
      if i == 1 then
        out[i] = { track = {
          ref = r,
          title = "Track " .. r.entity_id,
          duration_ms = 1234,
          track_no = 2,
          playable = false,
          artists = { { ref = ref("artist", "a1"), name = "Artist" } },
          album = { ref = ref("album", "al1"), title = "Album" },
          artwork = { owner = r, width = 300, height = 300 },
        } }
      else
        out[i] = { error = { code = "not_found", message = "missing", retryable = true } }
      end
    end
    return out
  end
  function get_album(r, ctx)
    if ctx.deadline_ms == nil then error("missing deadline") end
    return {
      ref = r,
      title = "Album",
      artists = { { ref = ref("album_artist", "aa1"), name = "AA" } },
      date = "2020-01-02",
      year = 2020,
      genres = { "pop", "rock" },
    }
  end
  function get_artist(r, ctx)
    return { ref = r, name = "Artist", sort_name = "Artist, The" }
  end
  function list_album_tracks(r, page, ctx)
    if page.cursor ~= "cursor-1" or page.limit ~= 10 or page.offset ~= 5 then
      error("bad page")
    end
    return {
      items = {
        { ref = ref("track", "t1"), title = "T1" },
        { ref = ref("track", "t2"), title = "T2", playable = false },
      },
      next_cursor = "cursor-2",
      has_more = true,
    }
  end
  function list_artist_albums(r, page, ctx)
    if page.limit ~= 50 or page.offset ~= 0 or page.cursor ~= nil then
      error("bad default page")
    end
    return { items = { { ref = ref("album", "al1"), title = "A1" } } }
  end
  local ok, err = host.register_library({
    id = lib,
    display_name = "Lua Demo",
    capabilities = { "catalog_read" },
    get_tracks = get_tracks,
    get_album = get_album,
    get_artist = get_artist,
    list_album_tracks = list_album_tracks,
    list_artist_albums = list_artist_albums,
  })
  if not ok then return false, tostring(err) end
)"));

  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);

  auto library = registry->library("lua-demo");
  ASSERT_NE(library, nullptr);
  auto reader_opt = library->capability<CatalogReader>();
  ASSERT_TRUE(reader_opt.has_value());
  auto &reader = reader_opt->get();

  media_library::CallContext ctx;
  ctx.cancel = std::make_shared<media_library::RequestCancel>(
      media_library::monotonic_ms() + 60000);
  ctx.locale = "zh-CN";

  const media_library::TrackRef track1{
      "lua-demo", media_library::EntityType::Track, "1"};
  const media_library::TrackRef track2{
      "lua-demo", media_library::EntityType::Track, "2"};
  const media_library::AlbumRef album{
      "lua-demo", media_library::EntityType::Album, "al1"};
  const media_library::ArtistRef artist{
      "lua-demo", media_library::EntityType::Artist, "ar1"};

  auto batch = reader.get_tracks({track1, track2}, ctx);
  ASSERT_TRUE(batch.ok()) << batch.error().message;
  ASSERT_EQ(batch.value().size(), 2u);
  ASSERT_TRUE(batch.value()[0].ok());
  const auto &first = batch.value()[0].value();
  EXPECT_EQ(first.title, "Track 1");
  EXPECT_EQ(first.duration_ms, 1234);
  EXPECT_EQ(first.track_no, 2);
  EXPECT_FALSE(first.playable);
  ASSERT_EQ(first.artists.size(), 1u);
  EXPECT_EQ(first.artists[0].name, "Artist");
  EXPECT_EQ(first.artists[0].ref.entity_type, media_library::EntityType::Artist);
  EXPECT_EQ(first.artists[0].ref.entity_id, "a1");
  ASSERT_TRUE(first.album.has_value());
  EXPECT_EQ(first.album->title, "Album");
  EXPECT_EQ(first.album->ref.entity_id, "al1");
  ASSERT_TRUE(first.artwork.has_value());
  EXPECT_EQ(first.artwork->kind, "primary");
  EXPECT_EQ(first.artwork->owner, track1);
  EXPECT_EQ(first.artwork->width, 300);
  EXPECT_EQ(first.artwork->height, 300);
  ASSERT_FALSE(batch.value()[1].ok());
  const auto &item_error = batch.value()[1].error();
  EXPECT_EQ(item_error.code, ErrorCode::NotFound);
  EXPECT_EQ(item_error.message, "missing");
  EXPECT_TRUE(item_error.retryable);
  EXPECT_EQ(item_error.library_id, "lua-demo");
  EXPECT_EQ(item_error.capability, "catalog_read");

  auto album_result = reader.get_album(album, ctx);
  ASSERT_TRUE(album_result.ok()) << album_result.error().message;
  EXPECT_EQ(album_result.value().title, "Album");
  EXPECT_EQ(album_result.value().year, 2020);
  ASSERT_EQ(album_result.value().artists.size(), 1u);
  EXPECT_EQ(album_result.value().artists[0].ref.entity_type,
            media_library::EntityType::AlbumArtist);
  EXPECT_EQ(album_result.value().artists[0].ref.entity_id, "aa1");
  EXPECT_EQ(album_result.value().date, "2020-01-02");
  EXPECT_EQ(album_result.value().genres.size(), 2u);

  auto artist_result = reader.get_artist(artist, ctx);
  ASSERT_TRUE(artist_result.ok()) << artist_result.error().message;
  EXPECT_EQ(artist_result.value().name, "Artist");
  EXPECT_EQ(artist_result.value().sort_name, "Artist, The");

  media_library::PageRequest page;
  page.cursor = "cursor-1";
  page.limit = 10;
  page.offset = 5;
  auto tracks_page = reader.list_album_tracks(album, page, ctx);
  ASSERT_TRUE(tracks_page.ok()) << tracks_page.error().message;
  ASSERT_EQ(tracks_page.value().items.size(), 2u);
  EXPECT_EQ(tracks_page.value().items[0].title, "T1");
  EXPECT_TRUE(tracks_page.value().items[0].playable);
  EXPECT_FALSE(tracks_page.value().items[1].playable);
  EXPECT_EQ(tracks_page.value().next_cursor, "cursor-2");
  EXPECT_TRUE(tracks_page.value().has_more);

  auto albums_page = reader.list_artist_albums(artist, {}, ctx);
  ASSERT_TRUE(albums_page.ok()) << albums_page.error().message;
  ASSERT_EQ(albums_page.value().items.size(), 1u);
  EXPECT_EQ(albums_page.value().items[0].title, "A1");
  EXPECT_EQ(albums_page.value().items[0].ref.entity_type,
            media_library::EntityType::Album);
  EXPECT_FALSE(albums_page.value().next_cursor.has_value());
  EXPECT_FALSE(albums_page.value().has_more);

  host.close();
}

TEST(PluginMediaModuleTest, CatalogReaderMapsScriptAndRuntimeErrors) {
  TempTree tree;
  tree.add_plugin("demo", "demo", catalog_plugin(R"(
  local function get_tracks(refs, ctx)
    return nil, { code = "not_found", message = "gone", retryable = true }
  end
  local function get_album(ref, ctx)
    return nil, { code = "weird_code", message = "huh" }
  end
  local function get_artist(ref, ctx)
    return { ref = { library_id = "lua-demo", entity_type = "artist", entity_id = "other" }, name = "A" }
  end
  local function list_album_tracks(ref, page, ctx)
    return "not a table"
  end
  local function list_artist_albums(ref, page, ctx)
    error("boom")
  end
  local ok, err = host.register_library({
    id = "lua-demo",
    capabilities = { "catalog_read" },
    get_tracks = get_tracks,
    get_album = get_album,
    get_artist = get_artist,
    list_album_tracks = list_album_tracks,
    list_artist_albums = list_artist_albums,
  })
  if not ok then return false, tostring(err) end
)"));

  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  auto library = registry->library("lua-demo");
  ASSERT_NE(library, nullptr);
  auto reader_opt = library->capability<CatalogReader>();
  ASSERT_TRUE(reader_opt.has_value());
  auto &reader = reader_opt->get();

  const media_library::CallContext ctx;
  const media_library::TrackRef track{
      "lua-demo", media_library::EntityType::Track, "1"};
  const media_library::AlbumRef album{
      "lua-demo", media_library::EntityType::Album, "al1"};
  const media_library::ArtistRef artist{
      "lua-demo", media_library::EntityType::Artist, "ar1"};

  auto batch = reader.get_tracks({track}, ctx);
  ASSERT_FALSE(batch.ok());
  EXPECT_EQ(batch.error().code, ErrorCode::NotFound);
  EXPECT_EQ(batch.error().message, "gone");
  EXPECT_TRUE(batch.error().retryable);
  EXPECT_EQ(batch.error().library_id, "lua-demo");
  EXPECT_EQ(batch.error().capability, "catalog_read");

  auto album_result = reader.get_album(album, ctx);
  ASSERT_FALSE(album_result.ok());
  EXPECT_EQ(album_result.error().code, ErrorCode::Internal);
  EXPECT_EQ(album_result.error().message, "huh");
  EXPECT_FALSE(album_result.error().retryable);
  EXPECT_EQ(album_result.error().library_id, "lua-demo");
  EXPECT_EQ(album_result.error().capability, "catalog_read");

  auto artist_result = reader.get_artist(artist, ctx);
  ASSERT_FALSE(artist_result.ok());
  EXPECT_EQ(artist_result.error().code, ErrorCode::Internal);
  EXPECT_EQ(artist_result.error().library_id, "lua-demo");
  EXPECT_EQ(artist_result.error().capability, "catalog_read");

  auto tracks_page = reader.list_album_tracks(album, {}, ctx);
  ASSERT_FALSE(tracks_page.ok());
  EXPECT_EQ(tracks_page.error().code, ErrorCode::Internal);

  auto albums_page = reader.list_artist_albums(artist, {}, ctx);
  ASSERT_FALSE(albums_page.ok());
  EXPECT_EQ(albums_page.error().code, ErrorCode::Internal);
  EXPECT_NE(albums_page.error().message.find("boom"), std::string::npos);

  host.close();
}

TEST(PluginMediaModuleTest, CatalogReaderRejectsMissingRequiredFields) {
  TempTree tree;
  tree.add_plugin("demo", "demo", catalog_plugin(R"(
  local function get_tracks(refs, ctx)
    return { { track = { ref = refs[1] } } }
  end
  local function get_album(ref, ctx)
    return { ref = ref }
  end
  local function get_artist(ref, ctx)
    return { ref = ref }
  end
  local function list_empty(ref, page, ctx) return { items = {} } end
  local ok, err = host.register_library({
    id = "lua-demo",
    capabilities = { "catalog_read" },
    get_tracks = get_tracks,
    get_album = get_album,
    get_artist = get_artist,
    list_album_tracks = list_empty,
    list_artist_albums = list_empty,
  })
  if not ok then return false, tostring(err) end
)"));

  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  auto library = registry->library("lua-demo");
  ASSERT_NE(library, nullptr);
  auto reader_opt = library->capability<CatalogReader>();
  ASSERT_TRUE(reader_opt.has_value());
  auto &reader = reader_opt->get();

  const media_library::CallContext ctx;
  const media_library::TrackRef track{
      "lua-demo", media_library::EntityType::Track, "1"};
  const media_library::AlbumRef album{
      "lua-demo", media_library::EntityType::Album, "al1"};
  const media_library::ArtistRef artist{
      "lua-demo", media_library::EntityType::Artist, "ar1"};

  auto batch = reader.get_tracks({track}, ctx);
  ASSERT_FALSE(batch.ok());
  EXPECT_EQ(batch.error().code, ErrorCode::Internal);
  EXPECT_EQ(batch.error().library_id, "lua-demo");
  EXPECT_EQ(batch.error().capability, "catalog_read");

  auto album_result = reader.get_album(album, ctx);
  ASSERT_FALSE(album_result.ok());
  EXPECT_EQ(album_result.error().code, ErrorCode::Internal);

  auto artist_result = reader.get_artist(artist, ctx);
  ASSERT_FALSE(artist_result.ok());
  EXPECT_EQ(artist_result.error().code, ErrorCode::Internal);

  host.close();
}

TEST(PluginMediaModuleTest, CatalogReaderReturnsStopErrorBeforeCallingLua) {
  TempTree tree;
  tree.add_plugin("demo", "demo", catalog_plugin(R"(
  local function forbidden(...) error("callback should not run") end
  local ok, err = host.register_library({
    id = "lua-demo",
    capabilities = { "catalog_read" },
    get_tracks = forbidden,
    get_album = forbidden,
    get_artist = forbidden,
    list_album_tracks = forbidden,
    list_artist_albums = forbidden,
  })
  if not ok then return false, tostring(err) end
)"));

  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  auto library = registry->library("lua-demo");
  ASSERT_NE(library, nullptr);
  auto reader_opt = library->capability<CatalogReader>();
  ASSERT_TRUE(reader_opt.has_value());
  auto &reader = reader_opt->get();

  const media_library::TrackRef track{
      "lua-demo", media_library::EntityType::Track, "1"};
  const media_library::AlbumRef album{
      "lua-demo", media_library::EntityType::Album, "al1"};
  const media_library::ArtistRef artist{
      "lua-demo", media_library::EntityType::Artist, "ar1"};
  media_library::CallContext cancelled_ctx;
  cancelled_ctx.cancel = std::make_shared<media_library::RequestCancel>();
  cancelled_ctx.cancel->cancel(media_library::StopReason::ClientGone);
  auto cancelled = reader.get_tracks({track}, cancelled_ctx);
  ASSERT_FALSE(cancelled.ok());
  EXPECT_EQ(cancelled.error().code, ErrorCode::Cancelled);
  EXPECT_EQ(cancelled.error().message, "client disconnected");
  EXPECT_EQ(cancelled.error().library_id, "lua-demo");
  EXPECT_EQ(cancelled.error().capability, "catalog_read");

  media_library::CallContext deadline_ctx;
  deadline_ctx.cancel = std::make_shared<media_library::RequestCancel>();
  deadline_ctx.cancel->cancel(media_library::StopReason::Deadline);
  auto timed_out = reader.list_artist_albums(artist, {}, deadline_ctx);
  ASSERT_FALSE(timed_out.ok());
  EXPECT_EQ(timed_out.error().code, ErrorCode::Timeout);
  EXPECT_TRUE(timed_out.error().retryable);
  EXPECT_EQ(timed_out.error().library_id, "lua-demo");
  EXPECT_EQ(timed_out.error().capability, "catalog_read");

  host.close();
}

TEST(PluginMediaModuleTest, CatalogReaderRejectsForeignRefsWithoutLuaCall) {
  TempTree tree;
  tree.add_plugin("demo", "demo", catalog_plugin(R"(
  local function forbidden(...) error("callback should not run") end
  local ok, err = host.register_library({
    id = "lua-demo",
    capabilities = { "catalog_read" },
    get_tracks = forbidden,
    get_album = forbidden,
    get_artist = forbidden,
    list_album_tracks = forbidden,
    list_artist_albums = forbidden,
  })
  if not ok then return false, tostring(err) end
)"));

  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  auto library = registry->library("lua-demo");
  ASSERT_NE(library, nullptr);
  auto reader_opt = library->capability<CatalogReader>();
  ASSERT_TRUE(reader_opt.has_value());
  auto &reader = reader_opt->get();
  const media_library::CallContext ctx;

  const media_library::TrackRef foreign_track{
      "other", media_library::EntityType::Track, "1"};
  auto batch = reader.get_tracks({foreign_track}, ctx);
  ASSERT_FALSE(batch.ok());
  EXPECT_EQ(batch.error().code, ErrorCode::InvalidRequest);

  auto empty = reader.get_tracks({}, ctx);
  ASSERT_TRUE(empty.ok());
  EXPECT_TRUE(empty.value().empty());

  const media_library::AlbumRef foreign_album{
      "other", media_library::EntityType::Album, "al1"};
  auto album_result = reader.get_album(foreign_album, ctx);
  ASSERT_FALSE(album_result.ok());
  EXPECT_EQ(album_result.error().code, ErrorCode::InvalidRequest);

  const media_library::AlbumRef wrong_type{
      "lua-demo", media_library::EntityType::Track, "al1"};
  auto page_result = reader.list_album_tracks(wrong_type, {}, ctx);
  ASSERT_FALSE(page_result.ok());
  EXPECT_EQ(page_result.error().code, ErrorCode::InvalidRequest);

  const media_library::ArtistRef empty_id{
      "lua-demo", media_library::EntityType::Artist, ""};
  auto artist_result = reader.get_artist(empty_id, ctx);
  ASSERT_FALSE(artist_result.ok());
  EXPECT_EQ(artist_result.error().code, ErrorCode::InvalidRequest);

  host.close();
}

TEST(PluginMediaModuleTest, RegistersMultipleLibrariesFromOnePlugin) {
  TempTree tree;
  tree.add_plugin("demo", "demo", catalog_plugin(R"(
  local ok, err = host.register_library({
    id = "lua-one",
    capabilities = { "catalog_read" },
    get_tracks = get_tracks,
    get_album = get_album,
    get_artist = get_artist,
    list_album_tracks = list_album_tracks,
    list_artist_albums = list_artist_albums,
  })
  if not ok then return false, tostring(err) end
  ok, err = host.register_library({
    id = "lua-two",
    display_name = "Lua Two",
    priority = -3,
    capabilities = { "catalog_read" },
    get_tracks = get_tracks,
    get_album = get_album,
    get_artist = get_artist,
    list_album_tracks = list_album_tracks,
    list_artist_albums = list_artist_albums,
  })
  if not ok then return false, tostring(err) end
)"));

  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  EXPECT_TRUE(registry->find("lua-one").has_value());
  const auto two = registry->find("lua-two");
  ASSERT_TRUE(two.has_value());
  EXPECT_EQ(two->display_name, "Lua Two");
  EXPECT_EQ(two->priority, -3);
  // display_name 缺省为 id。
  EXPECT_EQ(registry->find("lua-one")->display_name, "lua-one");

  host.close();
}

TEST(PluginMediaModuleTest, EmptyCapabilitiesStillRegistersLibrary) {
  TempTree tree;
  tree.add_plugin("demo", "demo", R"(
function setup(host, settings)
  local ok, err = host.register_library({ id = "plain-lib" })
  if not ok then return false, tostring(err) end
end
)");
  auto registry = media_library::make_library_registry();

  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  ASSERT_EQ(result.value().plugins.size(), 1u);
  auto registration = registry->find("plain-lib");
  ASSERT_TRUE(registration.has_value());
  EXPECT_EQ(registration->platform, PlatformKind::Lua);

  auto capabilities = registry->capabilities("plain-lib");
  ASSERT_TRUE(capabilities.has_value());
  EXPECT_FALSE(capabilities->supports(CapabilityId::CatalogRead));

  host.close();
}

TEST(PluginMediaModuleTest, MissingCatalogFunctionFailsPlugin) {
  TempTree tree;
  tree.add_plugin("01-good", "good", catalog_plugin(register_catalog_body("good-lib")));
  tree.add_plugin("02-bad", "bad", catalog_plugin(R"(
  local ok, err = host.register_library({
    id = "bad-lib",
    capabilities = { "catalog_read" },
    get_tracks = get_tracks,
    get_album = get_album,
    get_artist = get_artist,
    list_album_tracks = list_album_tracks,
    -- 缺少 list_artist_albums
  })
  if not ok then return false, tostring(err) end
)"));
  auto registry = media_library::make_library_registry();

  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok());
  ASSERT_EQ(result.value().plugins.size(), 1u);
  EXPECT_EQ(result.value().plugins[0].id, "good");
  ASSERT_EQ(result.value().errors.size(), 1u);
  EXPECT_TRUE(has_error_containing(result.value(), "list_artist_albums"))
      << result.value().errors[0];
  EXPECT_FALSE(registry->find("bad-lib").has_value());
  EXPECT_TRUE(registry->find("good-lib").has_value());

  host.close();
}

TEST(PluginMediaModuleTest, UnknownOrUnsupportedCapabilityFailsPlugin) {
  TempTree tree;
  tree.add_plugin("01-good", "good", catalog_plugin(register_catalog_body("good-lib")));
  tree.add_plugin("02-search", "search-plugin", R"(
function setup(host, settings)
  local ok, err = host.register_library({
    id = "search-lib",
    capabilities = { "search" },
  })
  if not ok then return false, tostring(err) end
end
)");
  tree.add_plugin("03-unknown", "unknown-plugin", R"(
function setup(host, settings)
  local ok, err = host.register_library({
    id = "weird-lib",
    capabilities = { "bogus" },
  })
  if not ok then return false, tostring(err) end
end
)");
  auto registry = media_library::make_library_registry();

  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok());
  ASSERT_EQ(result.value().plugins.size(), 1u);
  ASSERT_EQ(result.value().errors.size(), 2u);
  EXPECT_TRUE(has_error_containing(result.value(), "本阶段尚未支持"));
  EXPECT_TRUE(has_error_containing(result.value(), "未知能力"));
  EXPECT_FALSE(registry->find("search-lib").has_value());
  EXPECT_FALSE(registry->find("weird-lib").has_value());

  host.close();
}

TEST(PluginMediaModuleTest, DuplicateLibraryIdWithinPluginFails) {
  TempTree tree;
  tree.add_plugin("01-good", "good", catalog_plugin(register_catalog_body("good-lib")));
  tree.add_plugin("02-bad", "bad", catalog_plugin(R"(
  local ok, err = host.register_library({ id = "same-lib" })
  if not ok then return false, tostring(err) end
  ok, err = host.register_library({ id = "same-lib" })
  if not ok then return false, tostring(err) end
)"));
  auto registry = media_library::make_library_registry();

  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok());
  EXPECT_EQ(result.value().plugins.size(), 1u);
  ASSERT_EQ(result.value().errors.size(), 1u);
  EXPECT_TRUE(has_error_containing(result.value(), "重复的库 id"));
  EXPECT_FALSE(registry->find("same-lib").has_value());

  host.close();
}

TEST(PluginMediaModuleTest, DuplicateLibraryIdAcrossPluginsFailsOnlyLaterPlugin) {
  TempTree tree;
  tree.add_plugin("01-first", "first", catalog_plugin(register_catalog_body("same-lib")));
  tree.add_plugin("02-second", "second", catalog_plugin(register_catalog_body("same-lib")));
  auto registry = media_library::make_library_registry();

  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok());
  ASSERT_EQ(result.value().plugins.size(), 1u);
  EXPECT_EQ(result.value().plugins[0].id, "first");
  ASSERT_EQ(result.value().errors.size(), 1u);
  EXPECT_TRUE(has_error_containing(result.value(), "库 id 已注册"))
      << result.value().errors[0];

  const auto registration = registry->find("same-lib");
  ASSERT_TRUE(registration.has_value());
  EXPECT_EQ(registration->display_name, "Lua Demo");
  EXPECT_EQ(registry->list().size(), 1u);

  host.close();
}

TEST(PluginMediaModuleTest, CommitFailureRollsBackPreviouslyAddedLibraries) {
  TempTree tree;
  tree.add_plugin("demo", "demo", catalog_plugin(R"(
  local ok, err = host.register_library({ id = "fresh-lib" })
  if not ok then return false, tostring(err) end
  ok, err = host.register_library({ id = "taken-lib" })
  if not ok then return false, tostring(err) end
)"));
  auto registry = media_library::make_library_registry();
  ASSERT_TRUE(registry
                  ->add(std::make_shared<FakeLibrary>("taken-lib"),
                        registration_for("taken-lib", "Original"))
                  .ok());

  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();

  ASSERT_FALSE(result.ok());
  EXPECT_NE(result.error().message.find("库 id 已注册"), std::string::npos);
  // 冲突在 add 之前整体校验，因此 fresh-lib 不能被部分注册。
  EXPECT_FALSE(registry->find("fresh-lib").has_value());
  const auto taken = registry->find("taken-lib");
  ASSERT_TRUE(taken.has_value());
  EXPECT_EQ(taken->display_name, "Original");
}

TEST(PluginMediaModuleTest, RegisterLibraryWithoutMediaModuleIsUnavailable) {
  TempTree tree;
  tree.add_plugin("demo", "demo", R"(
function setup(host, settings)
  if host.register_library ~= nil then return false, "unexpected api" end
end
)");
  PluginHostOptions options;
  options.plugins_dir = tree.path();
  PluginHost host(std::move(options));

  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  EXPECT_EQ(result.value().plugins.size(), 1u);
}

TEST(PluginMediaModuleTest, RegisterLibraryErrorsAreReturnedNotThrown) {
  TempTree tree;
  tree.add_plugin("demo", "demo", R"(
function setup(host, settings)
  local ok, err = host.register_library("not a table")
  if ok ~= nil then return false, "expected nil" end
  if type(err) ~= "string" then return false, "expected error message" end
  ok, err = host.register_library({ id = 7 })
  if ok ~= nil or type(err) ~= "string" then return false, "expected type error" end
  ok, err = host.register_library({ id = "" })
  if ok ~= nil or type(err) ~= "string" then return false, "expected empty id error" end
end
)");
  auto registry = media_library::make_library_registry();

  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  EXPECT_EQ(result.value().plugins.size(), 1u);
  EXPECT_TRUE(registry->list().empty());

  host.close();
}

TEST(PluginMediaModuleTest, PlaylistOnlyLibraryListsAndGetsPlaylists) {
  TempTree tree;
  tree.add_plugin("demo", "demo", R"(
local lib = "lua-demo"
local function ref(kind, id)
  return { library_id = lib, entity_type = kind, entity_id = id }
end
local function list_playlists(page, ctx)
  if page.cursor ~= "c1" or page.limit ~= 10 or page.offset ~= 5 then
    error("bad page")
  end
  if ctx.locale ~= "zh-CN" or ctx.deadline_ms == nil then error("bad ctx") end
  if ctx.cancelled() then error("unexpected cancel") end
  return {
    items = {
      { ref = ref("playlist", "p1"), name = "Favorites" },
      { ref = ref("playlist", "p2"), name = "Road", description = "Drive",
        tracks = {
          { ref = ref("track", "t1"), title = "One", duration_ms = 1500 },
          { ref = ref("track", "t2"), title = "Two", playable = false },
        } },
    },
    next_cursor = "c2",
    has_more = true,
  }
end
local function get_playlist(r, ctx)
  if r.entity_id == "p3" then
    return nil, { code = "not_found", message = "missing", retryable = true }
  end
  if r.entity_id ~= "p1" then
    return { ref = ref("playlist", "other"), name = "Wrong" }
  end
  return {
    ref = r,
    name = "Favorites",
    description = "Mine",
    tracks = { { ref = ref("track", "t9"), title = "Nine" } },
  }
end
function setup(host, settings)
  local ok, err = host.register_library({
    id = lib,
    display_name = "Playlist Demo",
    capabilities = { "playlist_read" },
    list_playlists = list_playlists,
    get_playlist = get_playlist,
  })
  if not ok then return false, tostring(err) end
end
)");

  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  ASSERT_EQ(result.value().plugins.size(), 1u);

  auto library = registry->library("lua-demo");
  ASSERT_NE(library, nullptr);
  auto capabilities = library->capabilities();
  EXPECT_TRUE(capabilities.supports(CapabilityId::PlaylistRead));
  EXPECT_FALSE(capabilities.supports(CapabilityId::CatalogRead));

  auto reader_opt = library->capability<media_library::PlaylistReader>();
  ASSERT_TRUE(reader_opt.has_value());
  auto &reader = reader_opt->get();

  media_library::CallContext ctx;
  ctx.cancel = std::make_shared<media_library::RequestCancel>(
      media_library::monotonic_ms() + 60000);
  ctx.locale = "zh-CN";

  media_library::PageRequest page;
  page.cursor = "c1";
  page.limit = 10;
  page.offset = 5;
  auto listed = reader.list_playlists(page, ctx);
  ASSERT_TRUE(listed.ok()) << listed.error().message;
  EXPECT_EQ(listed.value().items.size(), 2u);
  EXPECT_EQ(listed.value().next_cursor, "c2");
  EXPECT_TRUE(listed.value().has_more);

  const auto &first = listed.value().items[0];
  EXPECT_EQ(first.ref.library_id, "lua-demo");
  EXPECT_EQ(first.ref.entity_type, media_library::EntityType::Playlist);
  EXPECT_EQ(first.ref.entity_id, "p1");
  EXPECT_EQ(first.name, "Favorites");
  EXPECT_EQ(first.description, "");
  EXPECT_TRUE(first.tracks.empty());

  const auto &second = listed.value().items[1];
  EXPECT_EQ(second.ref.entity_id, "p2");
  EXPECT_EQ(second.description, "Drive");
  ASSERT_EQ(second.tracks.size(), 2u);
  EXPECT_EQ(second.tracks[0].title, "One");
  EXPECT_EQ(second.tracks[0].duration_ms, 1500);
  EXPECT_TRUE(second.tracks[0].playable);
  EXPECT_FALSE(second.tracks[1].playable);

  const media_library::PlaylistRef p1{
      "lua-demo", media_library::EntityType::Playlist, "p1"};
  auto got = reader.get_playlist(p1, ctx);
  ASSERT_TRUE(got.ok()) << got.error().message;
  EXPECT_EQ(got.value().ref, p1);
  EXPECT_EQ(got.value().name, "Favorites");
  EXPECT_EQ(got.value().description, "Mine");
  ASSERT_EQ(got.value().tracks.size(), 1u);
  EXPECT_EQ(got.value().tracks[0].title, "Nine");

  const media_library::PlaylistRef p2{
      "lua-demo", media_library::EntityType::Playlist, "p2"};
  auto mismatch = reader.get_playlist(p2, ctx);
  ASSERT_FALSE(mismatch.ok());
  EXPECT_EQ(mismatch.error().code, ErrorCode::Internal);
  EXPECT_NE(mismatch.error().message.find("ref"), std::string::npos);
  EXPECT_EQ(mismatch.error().library_id, "lua-demo");
  EXPECT_EQ(mismatch.error().capability, "playlist_read");

  const media_library::PlaylistRef p3{
      "lua-demo", media_library::EntityType::Playlist, "p3"};
  auto script_error = reader.get_playlist(p3, ctx);
  ASSERT_FALSE(script_error.ok());
  EXPECT_EQ(script_error.error().code, ErrorCode::NotFound);
  EXPECT_EQ(script_error.error().message, "missing");
  EXPECT_TRUE(script_error.error().retryable);
  EXPECT_EQ(script_error.error().library_id, "lua-demo");
  EXPECT_EQ(script_error.error().capability, "playlist_read");

  const media_library::PlaylistRef foreign{
      "other", media_library::EntityType::Playlist, "p1"};
  auto foreign_result = reader.get_playlist(foreign, ctx);
  ASSERT_FALSE(foreign_result.ok());
  EXPECT_EQ(foreign_result.error().code, ErrorCode::InvalidRequest);
  EXPECT_EQ(foreign_result.error().capability, "playlist_read");

  const media_library::PlaylistRef wrong_type{
      "lua-demo", media_library::EntityType::Track, "p1"};
  auto wrong_type_result = reader.get_playlist(wrong_type, ctx);
  ASSERT_FALSE(wrong_type_result.ok());
  EXPECT_EQ(wrong_type_result.error().code, ErrorCode::InvalidRequest);
  EXPECT_EQ(wrong_type_result.error().capability, "playlist_read");

  host.close();
}

TEST(PluginMediaModuleTest, PlaylistCapabilityRequiresBothFunctionsAndCoexistsWithCatalog) {
  TempTree tree;
  tree.add_plugin("01-missing", "missing", R"(
function setup(host, settings)
  local ok, err = host.register_library({
    id = "missing-lib",
    capabilities = { "playlist_read" },
    list_playlists = function(page, ctx) return { items = {} } end,
  })
  if not ok then return false, tostring(err) end
end
)");
  tree.add_plugin("02-both", "both", R"(
local function ref(kind, id)
  return { library_id = "both-lib", entity_type = kind, entity_id = id }
end
local function get_tracks(refs, ctx) return {} end
local function get_album(r, ctx) return { ref = r, title = "A" } end
local function get_artist(r, ctx) return { ref = r, name = "Ar" } end
local function list_album_tracks(r, page, ctx) return { items = {} } end
local function list_artist_albums(r, page, ctx) return { items = {} } end
local function list_playlists(page, ctx) return { items = {} } end
local function get_playlist(r, ctx)
  return { ref = r, name = "P" }
end
function setup(host, settings)
  local ok, err = host.register_library({
    id = "both-lib",
    capabilities = { "catalog_read", "playlist_read" },
    get_tracks = get_tracks,
    get_album = get_album,
    get_artist = get_artist,
    list_album_tracks = list_album_tracks,
    list_artist_albums = list_artist_albums,
    list_playlists = list_playlists,
    get_playlist = get_playlist,
  })
  if not ok then return false, tostring(err) end
end
)");

  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  ASSERT_EQ(result.value().plugins.size(), 1u);
  ASSERT_EQ(result.value().errors.size(), 1u);
  EXPECT_TRUE(has_error_containing(result.value(), "playlist_read"))
      << result.value().errors[0];
  EXPECT_TRUE(has_error_containing(result.value(), "get_playlist"))
      << result.value().errors[0];
  EXPECT_FALSE(registry->find("missing-lib").has_value());

  auto library = registry->library("both-lib");
  ASSERT_NE(library, nullptr);
  auto capabilities = library->capabilities();
  EXPECT_TRUE(capabilities.supports(CapabilityId::CatalogRead));
  EXPECT_TRUE(capabilities.supports(CapabilityId::PlaylistRead));
  EXPECT_TRUE(library->capability<CatalogReader>().has_value());
  EXPECT_TRUE(library->capability<media_library::PlaylistReader>().has_value());

  host.close();
}
