// 媒体库扩展模块的单元测试。
//
// 用真实的 LibraryRegistry 与临时插件树验证：
// - host.register_library 的校验规则（id、能力、五个回调）；
// - setup 暂存、commit 注册、失败回滚；
// - LuaLibrary 的身份与 CatalogReader 壳。
// 本阶段 CatalogReader 只返回 Unsupported，不校验回调调用。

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

TEST(PluginMediaModuleTest, CatalogReaderReturnsUnsupportedForEveryMethod) {
  TempTree tree;
  tree.add_plugin("demo", "demo", catalog_plugin(register_catalog_body()));
  auto registry = media_library::make_library_registry();

  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);

  auto library = registry->library("lua-demo");
  ASSERT_TRUE(library != nullptr);
  auto reader = library->capability<CatalogReader>();
  ASSERT_TRUE(reader.has_value());

  const media_library::CallContext ctx;
  const media_library::TrackRef track{"lua-demo", media_library::EntityType::Track,
                                      "1"};
  const media_library::AlbumRef album{"lua-demo", media_library::EntityType::Album,
                                      "2"};
  const media_library::ArtistRef artist{
      "lua-demo", media_library::EntityType::Artist, "3"};
  const media_library::PageRequest page;

  auto batch = reader->get().get_tracks({track}, ctx);
  ASSERT_FALSE(batch.ok());
  EXPECT_EQ(batch.error().code, ErrorCode::Unsupported);

  auto single = reader->get().get_album(album, ctx);
  ASSERT_FALSE(single.ok());
  EXPECT_EQ(single.error().code, ErrorCode::Unsupported);

  auto artist_result = reader->get().get_artist(artist, ctx);
  ASSERT_FALSE(artist_result.ok());
  EXPECT_EQ(artist_result.error().code, ErrorCode::Unsupported);

  auto tracks_page = reader->get().list_album_tracks(album, page, ctx);
  ASSERT_FALSE(tracks_page.ok());
  EXPECT_EQ(tracks_page.error().code, ErrorCode::Unsupported);

  auto albums_page = reader->get().list_artist_albums(artist, page, ctx);
  ASSERT_FALSE(albums_page.ok());
  EXPECT_EQ(albums_page.error().code, ErrorCode::Unsupported);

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
