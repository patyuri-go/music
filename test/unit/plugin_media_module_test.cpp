// 媒体库扩展模块的单元测试。
//
// 用真实的 LibraryRegistry 与临时插件树验证：
// - host.register_library 的校验规则（id、能力、五个回调）；
// - setup 暂存、commit 注册、失败回滚；
// - LuaLibrary 的身份与 CatalogReader 回调调用/类型转换/错误映射。

#include "cache/cache_library.h"
#include "io/byte_io.h"
#include "media/library.h"
#include "media/library_priority.h"
#include "media/registry.h"
#include "plugin/byte_io.h"
#include "plugin/media/lua_library.h"
#include "plugin/media/media_library_module.h"
#include "plugin/plugin_host.h"

#include <gtest/gtest.h>

#include <unistd.h>

#include <atomic>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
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
using media_library::LibraryPriorityTable;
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
std::string register_catalog_body(const std::string &id = "lua-demo",
                                  int priority = 7) {
  return R"(
  local ok, err = host.register_library({
    id = ")" +
         id + R"(",
    display_name = "Lua Demo",
    priorities = { metadata = )" +
         std::to_string(priority) + R"( },
    capabilities = { host.enums.capability_id.catalog_read },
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

// 在真实注册表外面包一层，让指定库的 add() 失败，用来验证 commit 的回滚。
class FailingRegistry final : public LibraryRegistry {
public:
  FailingRegistry(std::shared_ptr<LibraryRegistry> inner, std::string fail_id)
      : inner_(std::move(inner)), fail_id_(std::move(fail_id)) {}

  media_library::Status
  add(std::shared_ptr<Library> library,
      const LibraryRegistration &registration) override {
    if (registration.library_id == fail_id_) {
      return media_library::Status::failure(media_library::Error::make(
          media_library::ErrorCode::Conflict, "forced add failure"));
    }
    return inner_->add(std::move(library), registration);
  }
  media_library::Status remove(std::string_view library_id) override {
    return inner_->remove(library_id);
  }
  std::optional<LibraryRegistration>
  find(std::string_view library_id) const override {
    return inner_->find(library_id);
  }
  std::shared_ptr<Library> library(std::string_view library_id) const override {
    return inner_->library(library_id);
  }
  std::optional<CapabilitySet>
  capabilities(std::string_view library_id) const override {
    return inner_->capabilities(library_id);
  }
  std::vector<LibraryRegistration> list() const override {
    return inner_->list();
  }
  std::vector<std::string> fallback_order() const override {
    return inner_->fallback_order();
  }
  std::vector<LibraryRegistration>
  candidates(CapabilityId capability, bool require_available) const override {
    return inner_->candidates(capability, require_available);
  }
  media_library::HealthSnapshot health(std::string_view library_id) const override {
    return inner_->health(library_id);
  }
  media_library::Result<media_library::LibraryLease>
  acquire(std::string_view library_id, CapabilityId capability,
          std::int64_t now_ms,
          const media_library::CallContext &ctx) override {
    return inner_->acquire(library_id, capability, now_ms, ctx);
  }
  media_library::Status
  refresh_capabilities(std::string_view library_id) override {
    return inner_->refresh_capabilities(library_id);
  }
  void shutdown() noexcept override { inner_->shutdown(); }

private:
  // acquire() 直接转发给 inner_，外层不会被 LibraryLease 使用；这两个钩子
  // 只用于满足接口。
  media_library::Status admit(std::string_view, std::int64_t,
                              const media_library::CallContext &) override {
    return media_library::Status::success();
  }
  void release(std::string_view,
               const std::optional<media_library::Error> &,
               std::int64_t) override {}

  std::shared_ptr<LibraryRegistry> inner_;
  std::string fail_id_;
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
    const std::shared_ptr<media_library::LibraryRegistry> &registry,
    std::shared_ptr<LibraryPriorityTable> priorities = nullptr,
    std::vector<std::string> reserved_library_ids = {},
    std::shared_ptr<media_library::CacheLibrary> cache = nullptr) {
  PluginHostOptions options;
  options.plugins_dir = tree.path();
  options.modules.push_back(std::make_shared<MediaLibraryModule>(
      registry, std::move(priorities), std::move(reserved_library_ids),
      std::move(cache)));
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
  auto priorities = std::make_shared<LibraryPriorityTable>();

  PluginHost host(host_options(tree, registry, priorities));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  ASSERT_EQ(result.value().plugins.size(), 1u);

  const auto registration = registry->find("lua-demo");
  ASSERT_TRUE(registration.has_value());
  EXPECT_EQ(registration->display_name, "Lua Demo");
  EXPECT_EQ(registration->platform, PlatformKind::Lua);
  EXPECT_TRUE(registration->enabled);
  EXPECT_EQ(priorities->value("metadata", "lua-demo"), 7);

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

TEST(PluginMediaModuleTest, CloseRemovesRegisteredLibrariesAndPriorities) {
  TempTree tree;
  tree.add_plugin("demo", "demo", catalog_plugin(register_catalog_body()));
  auto registry = media_library::make_library_registry();
  auto priorities = std::make_shared<LibraryPriorityTable>();

  {
    PluginHost host(host_options(tree, registry, priorities));
    auto result = host.load_all();
    ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
    ASSERT_TRUE(registry->find("lua-demo").has_value());
    EXPECT_EQ(priorities->value("metadata", "lua-demo"), 7);
  }

  EXPECT_TRUE(registry->list().empty());
  EXPECT_FALSE(priorities->value("metadata", "lua-demo").has_value());
}

TEST(PluginMediaModuleTest, IgnoresLegacyPriorityAndAcceptsEmptyPriorities) {
  TempTree tree;
  tree.add_plugin("demo", "demo", catalog_plugin(R"(
  local ok, err = host.register_library({
    id = "lua-legacy",
    priority = 999,
    priorities = {},
    capabilities = { host.enums.capability_id.catalog_read },
    get_tracks = get_tracks,
    get_album = get_album,
    get_artist = get_artist,
    list_album_tracks = list_album_tracks,
    list_artist_albums = list_artist_albums,
  })
  if not ok then return false, tostring(err) end
)"));
  auto registry = media_library::make_library_registry();
  auto priorities = std::make_shared<LibraryPriorityTable>();

  PluginHost host(host_options(tree, registry, priorities));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok());
  EXPECT_TRUE(result.value().errors.empty());
  EXPECT_TRUE(registry->find("lua-legacy").has_value());
  EXPECT_FALSE(priorities->value("metadata", "lua-legacy").has_value());
  host.close();
}

TEST(PluginMediaModuleTest, RejectsInvalidPriorities) {
  struct Case {
    std::string priority;
    std::string expected;
  };
  const std::vector<Case> cases = {
      {"{ bogus = 1 }", "未知 aspect"},
      {"{ metadata = 1.5 }", "必须是整数"},
      {"{ metadata = '1' }", "必须是整数"},
      {"{ metadata = -1 }", "超出范围"},
      {"{ metadata = 1000001 }", "超出范围"},
      {"{ lyrics = 1 }", "需要声明对应能力"},
  };

  for (const Case &item : cases) {
    SCOPED_TRACE(item.priority);
    TempTree tree;
    tree.add_plugin("01-good", "good",
                    catalog_plugin(register_catalog_body("good-lib")));
    tree.add_plugin("02-bad", "demo", catalog_plugin(R"(
  local ok, err = host.register_library({
    id = "lua-priority",
    priorities = )" + item.priority + R"(,
    capabilities = { host.enums.capability_id.catalog_read },
    get_tracks = get_tracks,
    get_album = get_album,
    get_artist = get_artist,
    list_album_tracks = list_album_tracks,
    list_artist_albums = list_artist_albums,
  })
  if not ok then return false, tostring(err) end
)"));
    auto registry = media_library::make_library_registry();
    auto priorities = std::make_shared<LibraryPriorityTable>();

    PluginHost host(host_options(tree, registry, priorities));
    auto result = host.load_all();

    ASSERT_TRUE(result.ok());
    ASSERT_EQ(result.value().errors.size(), 1u) << result.value().errors[0];
    EXPECT_TRUE(has_error_containing(result.value(), item.expected))
        << result.value().errors[0];
    EXPECT_FALSE(registry->find("lua-priority").has_value());
    EXPECT_FALSE(priorities->value("metadata", "lua-priority").has_value());
    host.close();
  }
}

TEST(PluginMediaModuleTest, RejectsReservedLibraryId) {
  TempTree tree;
  tree.add_plugin("01-good", "good",
                  catalog_plugin(register_catalog_body("good-lib")));
  tree.add_plugin("02-bad", "demo", catalog_plugin(R"(
  local ok, err = host.register_library({ id = "taken" })
  if not ok then return false, tostring(err) end
)"));
  auto registry = media_library::make_library_registry();

  PluginHost host(
      host_options(tree, registry, nullptr, std::vector<std::string>{"taken"}));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok());
  ASSERT_EQ(result.value().errors.size(), 1u);
  EXPECT_TRUE(has_error_containing(result.value(), "与配置库冲突"));
  EXPECT_FALSE(registry->find("taken").has_value());
  host.close();
}

TEST(PluginMediaModuleTest, AddFailureRollsBackLibrariesAndPriorities) {
  TempTree tree;
  tree.add_plugin("01-good", "good",
                  catalog_plugin(register_catalog_body("good-lib")));
  tree.add_plugin("02-bad", "demo", catalog_plugin(R"(
  local function register(id)
    local ok, err = host.register_library({
      id = id,
      priorities = { metadata = 1 },
      capabilities = { host.enums.capability_id.catalog_read },
      get_tracks = get_tracks,
      get_album = get_album,
      get_artist = get_artist,
      list_album_tracks = list_album_tracks,
      list_artist_albums = list_artist_albums,
    })
    if not ok then return false, tostring(err) end
    return true
  end
  local ok, err = register("lua-a")
  if not ok then return false, tostring(err) end
  ok, err = register("lua-b")
  if not ok then return false, tostring(err) end
)"));

  auto inner = media_library::make_library_registry();
  auto registry = std::make_shared<FailingRegistry>(inner, "lua-b");
  auto priorities = std::make_shared<LibraryPriorityTable>();

  PluginHost host(host_options(tree, registry, priorities));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok());
  ASSERT_EQ(result.value().errors.size(), 1u);
  EXPECT_TRUE(has_error_containing(result.value(), "注册库 'lua-b' 失败"))
      << result.value().errors[0];
  EXPECT_FALSE(inner->find("lua-a").has_value());
  EXPECT_FALSE(priorities->value("metadata", "lua-a").has_value());
  EXPECT_FALSE(priorities->value("metadata", "lua-b").has_value());
}

TEST(PluginMediaModuleTest, CommitFailureDoesNotWritePriorities) {
  TempTree tree;
  tree.add_plugin("01-good", "good",
                  catalog_plugin(register_catalog_body("good-lib")));
  tree.add_plugin("02-bad", "demo", catalog_plugin(R"(
  local ok, err = host.register_library({
    id = "fresh-lib",
    priorities = { metadata = 7 },
    capabilities = { host.enums.capability_id.catalog_read },
    get_tracks = get_tracks,
    get_album = get_album,
    get_artist = get_artist,
    list_album_tracks = list_album_tracks,
    list_artist_albums = list_artist_albums,
  })
  if not ok then return false, tostring(err) end
  ok, err = host.register_library({
    id = "taken-lib",
    priorities = { metadata = 9 },
    capabilities = { host.enums.capability_id.catalog_read },
    get_tracks = get_tracks,
    get_album = get_album,
    get_artist = get_artist,
    list_album_tracks = list_album_tracks,
    list_artist_albums = list_artist_albums,
  })
  if not ok then return false, tostring(err) end
)"));
  auto registry = media_library::make_library_registry();
  auto priorities = std::make_shared<LibraryPriorityTable>();
  ASSERT_TRUE(registry
                  ->add(std::make_shared<FakeLibrary>("taken-lib"),
                        registration_for("taken-lib", "Original"))
                  .ok());

  PluginHost host(host_options(tree, registry, priorities));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok());
  ASSERT_EQ(result.value().errors.size(), 1u);
  EXPECT_TRUE(has_error_containing(result.value(), "库 id 已注册"))
      << result.value().errors[0];
  EXPECT_FALSE(registry->find("fresh-lib").has_value());
  EXPECT_FALSE(priorities->value("metadata", "fresh-lib").has_value());
  EXPECT_FALSE(priorities->value("metadata", "taken-lib").has_value());
}

TEST(PluginMediaModuleTest, DuplicateLibraryIdKeepsExistingPriorities) {
  TempTree tree;
  tree.add_plugin("01-good", "good",
                  catalog_plugin(register_catalog_body("lua-shared", 7)));
  tree.add_plugin("02-dup", "dup",
                  catalog_plugin(register_catalog_body("lua-shared", 9)));
  auto registry = media_library::make_library_registry();
  auto priorities = std::make_shared<LibraryPriorityTable>();

  PluginHost host(host_options(tree, registry, priorities));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  ASSERT_EQ(result.value().errors.size(), 1u);
  EXPECT_TRUE(has_error_containing(result.value(), "库 id 已注册"))
      << result.value().errors[0];
  EXPECT_TRUE(registry->find("lua-shared").has_value());
  EXPECT_EQ(priorities->value("metadata", "lua-shared"), 7);

  host.close();
  EXPECT_FALSE(priorities->value("metadata", "lua-shared").has_value());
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
          artists = { { ref = ref(host.enums.entity_type.artist, "a1"), name = "Artist" } },
          album = { ref = ref(host.enums.entity_type.album, "al1"), title = "Album" },
          artwork = { owner = r, width = 300, height = 300 },
        } }
      else
        out[i] = { error = { code = host.enums.error_code.not_found, message = "missing", retryable = true } }
      end
    end
    return out
  end
  function get_album(r, ctx)
    if ctx.deadline_ms == nil then error("missing deadline") end
    return {
      ref = r,
      title = "Album",
      artists = { { ref = ref(host.enums.entity_type.album_artist, "aa1"), name = "AA" } },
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
        { ref = ref(host.enums.entity_type.track, "t1"), title = "T1" },
        { ref = ref(host.enums.entity_type.track, "t2"), title = "T2", playable = false },
      },
      next_cursor = "cursor-2",
      has_more = true,
    }
  end
  function list_artist_albums(r, page, ctx)
    if page.limit ~= 50 or page.offset ~= 0 or page.cursor ~= nil then
      error("bad default page")
    end
    return { items = { { ref = ref(host.enums.entity_type.album, "al1"), title = "A1" } } }
  end
  local ok, err = host.register_library({
    id = lib,
    display_name = "Lua Demo",
    capabilities = { host.enums.capability_id.catalog_read },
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
    return nil, { code = host.enums.error_code.not_found, message = "gone", retryable = true }
  end
  local function get_album(ref, ctx)
    return nil, { code = "weird_code", message = "huh" }
  end
  local function get_artist(ref, ctx)
    return { ref = { library_id = "lua-demo", entity_type = host.enums.entity_type.artist, entity_id = "other" }, name = "A" }
  end
  local function list_album_tracks(ref, page, ctx)
    return "not a table"
  end
  local function list_artist_albums(ref, page, ctx)
    error("boom")
  end
  local ok, err = host.register_library({
    id = "lua-demo",
    capabilities = { host.enums.capability_id.catalog_read },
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
    capabilities = { host.enums.capability_id.catalog_read },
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
    capabilities = { host.enums.capability_id.catalog_read },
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
    capabilities = { host.enums.capability_id.catalog_read },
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
    capabilities = { host.enums.capability_id.catalog_read },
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
    priorities = { metadata = 3 },
    capabilities = { host.enums.capability_id.catalog_read },
    get_tracks = get_tracks,
    get_album = get_album,
    get_artist = get_artist,
    list_album_tracks = list_album_tracks,
    list_artist_albums = list_artist_albums,
  })
  if not ok then return false, tostring(err) end
)"));

  auto registry = media_library::make_library_registry();
  auto priorities = std::make_shared<LibraryPriorityTable>();
  PluginHost host(host_options(tree, registry, priorities));
  auto result = host.load_all();

  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  EXPECT_TRUE(registry->find("lua-one").has_value());
  const auto two = registry->find("lua-two");
  ASSERT_TRUE(two.has_value());
  EXPECT_EQ(two->display_name, "Lua Two");
  EXPECT_EQ(priorities->value("metadata", "lua-two"), 3);
  EXPECT_FALSE(priorities->value("metadata", "lua-one").has_value());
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
    capabilities = { host.enums.capability_id.catalog_read },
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

TEST(PluginMediaModuleTest, UnknownCapabilityFailsPlugin) {
  TempTree tree;
  tree.add_plugin("01-good", "good", catalog_plugin(register_catalog_body("good-lib")));
  tree.add_plugin("02-unknown", "unknown-plugin", R"(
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
  ASSERT_EQ(result.value().errors.size(), 1u);
  EXPECT_TRUE(has_error_containing(result.value(), "未知能力"));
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
-- 回调定义在 setup 之前，用上值保存 host.enums。
local enums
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
      { ref = ref(enums.entity_type.playlist, "p1"), name = "Favorites" },
      { ref = ref(enums.entity_type.playlist, "p2"), name = "Road", description = "Drive",
        tracks = {
          { ref = ref(enums.entity_type.track, "t1"), title = "One", duration_ms = 1500 },
          { ref = ref(enums.entity_type.track, "t2"), title = "Two", playable = false },
        } },
    },
    next_cursor = "c2",
    has_more = true,
  }
end
local function get_playlist(r, ctx)
  if r.entity_id == "p3" then
    return nil, { code = enums.error_code.not_found, message = "missing", retryable = true }
  end
  if r.entity_id ~= "p1" then
    return { ref = ref(enums.entity_type.playlist, "other"), name = "Wrong" }
  end
  return {
    ref = r,
    name = "Favorites",
    description = "Mine",
    tracks = { { ref = ref(enums.entity_type.track, "t9"), title = "Nine" } },
  }
end
function setup(host, settings)
  enums = host.enums
  local ok, err = host.register_library({
    id = lib,
    display_name = "Playlist Demo",
    capabilities = { enums.capability_id.playlist_read },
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
    capabilities = { host.enums.capability_id.playlist_read },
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
    capabilities = { host.enums.capability_id.catalog_read, host.enums.capability_id.playlist_read },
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

namespace {

using media_library::ArtworkBytes;
using media_library::ArtworkProvider;
using media_library::ArtworkRef;
using media_library::CallContext;
using media_library::EntityType;
using media_library::RequestCancel;
using media_library::ResolvedStream;
using media_library::RestrictionCode;
using media_library::SourceRef;
using media_library::StreamIntent;
using media_library::StreamResolver;
using media_library::TrackRef;
using media_library::LyricItem;
using media_library::LyricItemKind;
using media_library::LyricLine;
using media_library::LyricRuby;
using media_library::LyricWord;
using media_library::Lyrics;
using media_library::LyricsMode;
using media_library::LyricsProvider;
using media_library::AlbumInfo;
using media_library::ArtistInfo;
using media_library::InfoProvider;
using media_library::SearchHit;
using media_library::SearchQuery;
using media_library::Searcher;
using musicd::plugin::LuaLibrary;
using musicd::Error;
using musicd::ErrorCode;
using musicd::Status;
using musicd::io::ByteIoError;
using musicd::io::ByteSpan;
using musicd::io::IByteReader;
using musicd::io::IStreamMetadata;
using musicd::io::StreamInfo;
using musicd::plugin::ByteIoSubmit;
using musicd::plugin::PluginModuleContext;
using musicd::plugin::wrap_byte_reader;

std::string stream_plugin(const std::string &callback_body) {
  return "function setup(host, settings)\n"
         "  local function resolve_playback(ref, intent, ctx)\n" +
         callback_body +
         "\n  end\n"
         "  local ok, err = host.register_library({\n"
         "    id = \"lua-stream\",\n"
         "    capabilities = { host.enums.capability_id.stream_resolve },\n"
         "    resolve_playback = resolve_playback,\n"
         "  })\n"
         "  if not ok then return false, tostring(err) end\n"
         "end\n";
}

std::string artwork_plugin(const std::string &provider_body,
                           const std::string &location_body) {
  return "function setup(host, settings)\n"
         "  local function get_artwork(owner, ctx)\n" +
         provider_body +
         "\n  end\n"
         "  local function artwork_location(ref, intent, ctx)\n" +
         location_body +
         "\n  end\n"
         "  local ok, err = host.register_library({\n"
         "    id = \"lua-artwork\",\n"
         "    capabilities = { host.enums.capability_id.artwork_read },\n"
         "    get_artwork = get_artwork,\n"
         "    artwork_location = artwork_location,\n"
         "  })\n"
         "  if not ok then return false, tostring(err) end\n"
         "end\n";
}

std::string lyrics_plugin(const std::string &callback_body) {
  return "function setup(host, settings)\n"
         "  local function get_lyrics(ref, ctx)\n" +
         callback_body +
         "\n  end\n"
         "  local ok, err = host.register_library({\n"
         "    id = \"lua-lyrics\",\n"
         "    capabilities = { host.enums.capability_id.lyrics_read },\n"
         "    get_lyrics = get_lyrics,\n"
         "  })\n"
         "  if not ok then return false, tostring(err) end\n"
         "end\n";
}

std::string info_plugin(const std::string &album_body,
                        const std::string &artist_body) {
  return "function setup(host, settings)\n"
         "  local function get_album_info(ref, ctx)\n" +
         album_body +
         "\n  end\n"
         "  local function get_artist_info(ref, ctx)\n" +
         artist_body +
         "\n  end\n"
         "  local ok, err = host.register_library({\n"
         "    id = \"lua-info\",\n"
         "    capabilities = { host.enums.capability_id.info_read },\n"
         "    get_album_info = get_album_info,\n"
         "    get_artist_info = get_artist_info,\n"
         "  })\n"
         "  if not ok then return false, tostring(err) end\n"
         "end\n";
}

std::string search_plugin(const std::string &callback_body) {
  return "function setup(host, settings)\n"
         "  local function search(query, ctx)\n" +
         callback_body +
         "\n  end\n"
         "  local ok, err = host.register_library({\n"
         "    id = \"lua-search\",\n"
         "    capabilities = { host.enums.capability_id.search },\n"
         "    search = search,\n"
         "  })\n"
         "  if not ok then return false, tostring(err) end\n"
         "end\n";
}

class PlainReader final : public IByteReader {
public:
  musicd::Result<std::size_t, ByteIoError> read(ByteSpan) override {
    return musicd::Result<std::size_t, ByteIoError>::success(0);
  }
};

class FailingPrepareReader final : public IByteReader,
                                   public IStreamMetadata {
public:
  musicd::Result<std::size_t, ByteIoError> read(ByteSpan) override {
    return musicd::Result<std::size_t, ByteIoError>::success(0);
  }
  StreamInfo info() const override {
    StreamInfo info;
    info.mime_type = "audio/fail";
    info.size_bytes = 42;
    return info;
  }
  Status prepare() override {
    Error error =
        Error::make(ErrorCode::ProviderUnavailable, "upstream down");
    error.retryable = true;
    return Status::failure(std::move(error));
  }
};

class NonSeekableReader final : public IByteReader,
                                public IStreamMetadata {
public:
  musicd::Result<std::size_t, ByteIoError> read(ByteSpan) override {
    return musicd::Result<std::size_t, ByteIoError>::success(0);
  }
  StreamInfo info() const override {
    StreamInfo info;
    info.mime_type = "audio/nonseek";
    info.size_bytes = 7;
    info.seekable = false;
    info.etag = "etag-1";
    return info;
  }
  Status prepare() override { return Status::success(); }
};

class PendingReader final : public IByteReader, public IStreamMetadata {
public:
  musicd::Result<std::size_t, ByteIoError> read(ByteSpan) override {
    return musicd::Result<std::size_t, ByteIoError>::success(0);
  }
  StreamInfo info() const override {
    StreamInfo info;
    info.mime_type = "audio/pending";
    info.size_bytes = 3;
    return info;
  }
  Status prepare() override { return Status::success(); }
};

class AbortTrackingReader final : public IByteReader,
                                  public IStreamMetadata {
public:
  static std::atomic<int> aborted;
  musicd::Result<std::size_t, ByteIoError> read(ByteSpan) override {
    return musicd::Result<std::size_t, ByteIoError>::success(0);
  }
  StreamInfo info() const override {
    StreamInfo info;
    info.mime_type = "image/abort";
    info.size_bytes = 1;
    info.seekable = false;
    return info;
  }
  Status prepare() override { return Status::success(); }
  void abort() noexcept override { aborted.fetch_add(1); }
};

std::atomic<int> AbortTrackingReader::aborted{0};

class TestReaderModule final : public PluginHostModule {
public:
  Status install(const PluginModuleContext &ctx) override {
    sol::table host = ctx.host_table;
    auto executor = ctx.executor;
    host["plain_reader"] = [executor](sol::this_state ts) -> sol::object {
      return wrap_byte_reader(sol::state_view(ts), executor,
                              std::make_unique<PlainReader>());
    };
    host["failing_prepare_reader"] =
        [executor](sol::this_state ts) -> sol::object {
      return wrap_byte_reader(sol::state_view(ts), executor,
                              std::make_unique<FailingPrepareReader>());
    };
    host["non_seekable_reader"] =
        [executor](sol::this_state ts) -> sol::object {
      return wrap_byte_reader(sol::state_view(ts), executor,
                              std::make_unique<NonSeekableReader>());
    };
    host["pending_reader"] = [executor](sol::this_state ts) -> sol::object {
      ByteIoSubmit submit = [](std::function<void()> task) {
        (void)task;
        return true;
      };
      return wrap_byte_reader(sol::state_view(ts), executor,
                              std::make_unique<PendingReader>(),
                              std::move(submit));
    };
    host["abort_tracking_reader"] =
        [executor](sol::this_state ts) -> sol::object {
      return wrap_byte_reader(sol::state_view(ts), executor,
                              std::make_unique<AbortTrackingReader>());
    };
    return Status::success();
  }
  Status commit(const PluginModuleContext &) override {
    return Status::success();
  }
  void discard(const PluginModuleContext &) noexcept override {}
  void close() noexcept override {}
};

PluginHostOptions stream_host_options(
    const TempTree &tree,
    const std::shared_ptr<media_library::LibraryRegistry> &registry) {
  auto options = host_options(tree, registry);
  options.modules.insert(options.modules.begin(),
                         std::make_shared<TestReaderModule>());
  return options;
}

} // namespace

TEST(PluginMediaModuleTest, StreamResolveRegistersIndependentlyAndMapsMetadata) {
  TempTree tree;
  tree.add_plugin("01-stream", "stream",
                  stream_plugin(R"(
    if intent ~= host.enums.stream_intent.metadata_only then
      return nil, { code = host.enums.error_code.invalid_request, message = "bad intent " .. tostring(intent) }
    end
    if ref.library_id ~= "lua-stream" or ref.entity_type ~= host.enums.entity_type.track or ref.entity_id ~= "t1" then
      return nil, { code = host.enums.error_code.invalid_request, message = "bad ref" }
    end
    if ctx.locale ~= "zh-CN" or ctx.cancelled() then
      return nil, { code = host.enums.error_code.invalid_request, message = "bad ctx" }
    end
    return {
      metadata = {
        mime_type = "audio/flac",
        size_bytes = 123,
        etag = "tag-1",
        bitrate_kbps = 999,
        quality = "lossless",
        restrictions = { { code = host.enums.restriction_code.auth_required, message = "login" } },
      },
    }
  )"));
  tree.add_plugin("02-plain", "plain", R"(
function setup(host, settings)
  local ok, err = host.register_library({ id = "plain-lib" })
  if not ok then return false, tostring(err) end
end
)");
  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  ASSERT_EQ(result.value().plugins.size(), 2u);

  auto library = registry->library("lua-stream");
  ASSERT_NE(library, nullptr);
  const auto capabilities = library->capabilities();
  EXPECT_TRUE(capabilities.supports(CapabilityId::StreamResolve));
  EXPECT_FALSE(capabilities.supports(CapabilityId::CatalogRead));
  EXPECT_FALSE(capabilities.supports(CapabilityId::PlaylistRead));
  EXPECT_FALSE(library->capability<CatalogReader>().has_value());
  EXPECT_FALSE(library->capability<media_library::PlaylistReader>().has_value());
  auto resolver_opt = library->capability<StreamResolver>();
  ASSERT_TRUE(resolver_opt.has_value());

  auto plain = registry->library("plain-lib");
  ASSERT_NE(plain, nullptr);
  EXPECT_FALSE(plain->capability<StreamResolver>().has_value());

  CallContext ctx;
  ctx.locale = "zh-CN";
  ctx.cancel = std::make_shared<RequestCancel>();
  const TrackRef ref{"lua-stream", EntityType::Track, "t1"};
  auto resolved =
      resolver_opt->get().resolve_playback(ref, StreamIntent::MetadataOnly, ctx);
  ASSERT_TRUE(resolved.ok());
  const auto &metadata = resolved.value().metadata;
  EXPECT_EQ(metadata.owner, ref);
  EXPECT_EQ(metadata.mime_type, "audio/flac");
  EXPECT_EQ(metadata.size_bytes, 123);
  EXPECT_FALSE(metadata.seekable);
  ASSERT_TRUE(metadata.etag.has_value());
  EXPECT_EQ(*metadata.etag, "tag-1");
  EXPECT_EQ(metadata.bitrate_kbps, 999);
  EXPECT_EQ(metadata.quality, "lossless");
  ASSERT_EQ(metadata.restrictions.size(), 1u);
  EXPECT_EQ(metadata.restrictions[0].code, RestrictionCode::AuthRequired);
  EXPECT_EQ(metadata.restrictions[0].message, "login");
  EXPECT_EQ(resolved.value().stream, nullptr);

  host.close();
}

TEST(PluginMediaModuleTest, StreamResolveRequiresResolvePlaybackCallback) {
  TempTree tree;
  tree.add_plugin("01-good", "good", stream_plugin(R"(
    return { metadata = {} }
  )"));
  tree.add_plugin("02-bad", "bad", R"(
function setup(host, settings)
  local ok, err = host.register_library({
    id = "missing-resolver",
    capabilities = { host.enums.capability_id.stream_resolve },
  })
  if not ok then return false, tostring(err) end
end
)");
  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok());
  ASSERT_EQ(result.value().errors.size(), 1u);
  EXPECT_TRUE(has_error_containing(result.value(), "resolve_playback"))
      << result.value().errors[0];
  EXPECT_FALSE(registry->find("missing-resolver").has_value());
  host.close();
}

TEST(PluginMediaModuleTest, StreamResolveMetadataOnlyDefaultsAndValidation) {
  TempTree tree;
  tree.add_plugin("demo", "demo", stream_plugin(R"(
    if ref.entity_id == "defaults" then
      return { metadata = {} }
    end
    if ref.entity_id == "missing-metadata" then
      return {}
    end
    if ref.entity_id == "bad-size" then
      return { metadata = { size_bytes = -2 } }
    end
    if ref.entity_id == "bad-bitrate" then
      return { metadata = { bitrate_kbps = "high" } }
    end
    if ref.entity_id == "with-reader" then
      return { metadata = {}, reader = host.bytes.reader("x") }
    end
    if ref.entity_id == "script-error" then
      return nil, { code = host.enums.error_code.provider_unavailable, message = "upstream says no", retryable = true }
    end
    return nil, { code = host.enums.error_code.invalid_request, message = "unknown case" }
  )"));
  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  auto library = registry->library("lua-stream");
  ASSERT_NE(library, nullptr);
  auto resolver_opt = library->capability<StreamResolver>();
  ASSERT_TRUE(resolver_opt.has_value());
  auto &resolver = resolver_opt->get();
  CallContext ctx;
  ctx.cancel = std::make_shared<RequestCancel>();

  auto resolve = [&](const std::string &id) {
    return resolver.resolve_playback(
        TrackRef{"lua-stream", EntityType::Track, id},
        StreamIntent::MetadataOnly, ctx);
  };

  auto defaults = resolve("defaults");
  ASSERT_TRUE(defaults.ok());
  const auto &default_metadata = defaults.value().metadata;
  EXPECT_EQ(default_metadata.owner,
            (TrackRef{"lua-stream", EntityType::Track, "defaults"}));
  EXPECT_EQ(default_metadata.mime_type, "");
  EXPECT_EQ(default_metadata.size_bytes, -1);
  EXPECT_FALSE(default_metadata.seekable);
  EXPECT_FALSE(default_metadata.etag.has_value());
  EXPECT_EQ(default_metadata.bitrate_kbps, 0);
  EXPECT_EQ(default_metadata.quality, "");
  EXPECT_TRUE(default_metadata.restrictions.empty());
  EXPECT_EQ(defaults.value().stream, nullptr);

  auto missing_metadata = resolve("missing-metadata");
  ASSERT_FALSE(missing_metadata.ok());
  EXPECT_EQ(missing_metadata.error().code, ErrorCode::Internal);
  EXPECT_EQ(missing_metadata.error().library_id, "lua-stream");
  EXPECT_EQ(missing_metadata.error().capability, "stream_resolve");

  auto bad_size = resolve("bad-size");
  ASSERT_FALSE(bad_size.ok());
  EXPECT_EQ(bad_size.error().code, ErrorCode::Internal);
  EXPECT_EQ(bad_size.error().library_id, "lua-stream");
  EXPECT_EQ(bad_size.error().capability, "stream_resolve");

  auto bad_bitrate = resolve("bad-bitrate");
  ASSERT_FALSE(bad_bitrate.ok());
  EXPECT_EQ(bad_bitrate.error().code, ErrorCode::Internal);

  auto with_reader = resolve("with-reader");
  ASSERT_FALSE(with_reader.ok());
  EXPECT_EQ(with_reader.error().code, ErrorCode::InvalidRequest);
  EXPECT_EQ(with_reader.error().library_id, "lua-stream");
  EXPECT_EQ(with_reader.error().capability, "stream_resolve");

  auto script_error = resolve("script-error");
  ASSERT_FALSE(script_error.ok());
  EXPECT_EQ(script_error.error().code, ErrorCode::ProviderUnavailable);
  EXPECT_EQ(script_error.error().message, "upstream says no");
  EXPECT_TRUE(script_error.error().retryable);
  EXPECT_EQ(script_error.error().library_id, "lua-stream");
  EXPECT_EQ(script_error.error().capability, "stream_resolve");

  host.close();
}

TEST(PluginMediaModuleTest, StreamResolveStoppedAndForeignRefSkipLua) {
  TempTree tree;
  tree.add_plugin("demo", "demo", stream_plugin(R"(
    error("callback should not run")
  )"));
  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  auto library = registry->library("lua-stream");
  ASSERT_NE(library, nullptr);
  auto resolver_opt = library->capability<StreamResolver>();
  ASSERT_TRUE(resolver_opt.has_value());
  auto &resolver = resolver_opt->get();

  CallContext stopped;
  stopped.cancel = std::make_shared<RequestCancel>();
  stopped.cancel->cancel(media_library::StopReason::ClientGone);
  auto cancelled = resolver.resolve_playback(
      TrackRef{"lua-stream", EntityType::Track, "t1"},
      StreamIntent::MetadataOnly, stopped);
  ASSERT_FALSE(cancelled.ok());
  EXPECT_EQ(cancelled.error().code, ErrorCode::Cancelled);
  EXPECT_EQ(cancelled.error().message, "client disconnected");
  EXPECT_EQ(cancelled.error().library_id, "lua-stream");
  EXPECT_EQ(cancelled.error().capability, "stream_resolve");

  CallContext ctx;
  ctx.cancel = std::make_shared<RequestCancel>();
  auto foreign = resolver.resolve_playback(
      TrackRef{"other", EntityType::Track, "t1"},
      StreamIntent::MetadataOnly, ctx);
  ASSERT_FALSE(foreign.ok());
  EXPECT_EQ(foreign.error().code, ErrorCode::InvalidRequest);
  EXPECT_EQ(foreign.error().library_id, "lua-stream");
  EXPECT_EQ(foreign.error().capability, "stream_resolve");

  auto wrong_type = resolver.resolve_playback(
      TrackRef{"lua-stream", EntityType::Album, "t1"},
      StreamIntent::OpenStream, ctx);
  ASSERT_FALSE(wrong_type.ok());
  EXPECT_EQ(wrong_type.error().code, ErrorCode::InvalidRequest);
  EXPECT_EQ(wrong_type.error().library_id, "lua-stream");
  EXPECT_EQ(wrong_type.error().capability, "stream_resolve");

  host.close();
}

TEST(PluginMediaModuleTest, StreamResolveOpenStreamTransfersReaderAndFallsBack) {
  TempTree tree;
  tree.add_plugin("demo", "demo", stream_plugin(R"(
    if intent ~= host.enums.stream_intent.open_stream then
      return nil, { code = host.enums.error_code.invalid_request, message = "unexpected intent " .. tostring(intent) }
    end
    local reader = host.bytes.reader("hello")
    return {
      metadata = {
        mime_type = "audio/test",
        bitrate_kbps = 128,
        quality = "lossless",
        restrictions = { { code = host.enums.restriction_code.auth_required, message = "login" } },
      },
      reader = reader,
    }
  )"));
  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  auto library = registry->library("lua-stream");
  ASSERT_NE(library, nullptr);
  auto resolver_opt = library->capability<StreamResolver>();
  ASSERT_TRUE(resolver_opt.has_value());

  CallContext ctx;
  ctx.cancel = std::make_shared<RequestCancel>();
  const TrackRef ref{"lua-stream", EntityType::Track, "t-open"};
  auto resolved = resolver_opt->get().resolve_playback(
      ref, StreamIntent::OpenStream, ctx);
  ASSERT_TRUE(resolved.ok());
  const auto &metadata = resolved.value().metadata;
  EXPECT_EQ(metadata.owner, ref);
  EXPECT_EQ(metadata.mime_type, "audio/test");
  EXPECT_EQ(metadata.size_bytes, 5);
  EXPECT_TRUE(metadata.seekable);
  EXPECT_FALSE(metadata.etag.has_value());
  EXPECT_EQ(metadata.bitrate_kbps, 128);
  EXPECT_EQ(metadata.quality, "lossless");
  ASSERT_EQ(metadata.restrictions.size(), 1u);
  EXPECT_EQ(metadata.restrictions[0].code, RestrictionCode::AuthRequired);

  auto &stream = resolved.value().stream;
  ASSERT_NE(stream, nullptr);
  auto *seekable = musicd::io::as_seekable(stream.get());
  ASSERT_NE(seekable, nullptr);
  std::byte buffer[16];
  auto first =
      stream->read(ByteSpan(buffer, sizeof(buffer)));
  ASSERT_TRUE(first.ok());
  ASSERT_EQ(first.value(), 5u);
  EXPECT_EQ(std::string(reinterpret_cast<const char *>(buffer),
                        first.value()),
            "hello");
  ASSERT_TRUE(seekable->seek(0).ok());
  auto second = stream->read(ByteSpan(buffer, sizeof(buffer)));
  ASSERT_TRUE(second.ok());
  ASSERT_EQ(second.value(), 5u);
  EXPECT_EQ(std::string(reinterpret_cast<const char *>(buffer),
                        second.value()),
            "hello");
  stream.reset();

  host.close();
}

TEST(PluginMediaModuleTest, StreamResolveOpenStreamReaderValidation) {
  TempTree tree;
  tree.add_plugin("demo", "demo", stream_plugin(R"(
    if intent ~= host.enums.stream_intent.open_stream then
      return { metadata = {} }
    end
    if ref.entity_id == "plain" then
      return { metadata = {}, reader = host.plain_reader() }
    end
    if ref.entity_id == "fail-prepare" then
      return { metadata = {}, reader = host.failing_prepare_reader() }
    end
    if ref.entity_id == "seek-true" then
      return { metadata = { seekable = true }, reader = host.non_seekable_reader() }
    end
    if ref.entity_id == "seek-fallback" then
      return { metadata = { bitrate_kbps = 64 }, reader = host.non_seekable_reader() }
    end
    if ref.entity_id == "bad-reader" then
      return { metadata = {}, reader = 42 }
    end
    if ref.entity_id == "missing-reader" then
      return { metadata = {} }
    end
    if ref.entity_id == "closed-reader" then
      local reader = host.bytes.reader("x")
      reader:close()
      return { metadata = {}, reader = reader }
    end
    return nil, { code = host.enums.error_code.invalid_request, message = "unknown case" }
  )"));
  auto registry = media_library::make_library_registry();
  PluginHost host(stream_host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  auto library = registry->library("lua-stream");
  ASSERT_NE(library, nullptr);
  auto resolver_opt = library->capability<StreamResolver>();
  ASSERT_TRUE(resolver_opt.has_value());
  auto &resolver = resolver_opt->get();
  CallContext ctx;
  ctx.cancel = std::make_shared<RequestCancel>();

  auto resolve = [&](const std::string &id) {
    return resolver.resolve_playback(
        TrackRef{"lua-stream", EntityType::Track, id},
        StreamIntent::OpenStream, ctx);
  };

  auto plain = resolve("plain");
  ASSERT_FALSE(plain.ok());
  EXPECT_EQ(plain.error().code, ErrorCode::Internal);
  EXPECT_NE(plain.error().message.find("流元数据"), std::string::npos);
  EXPECT_EQ(plain.error().library_id, "lua-stream");
  EXPECT_EQ(plain.error().capability, "stream_resolve");

  auto fail_prepare = resolve("fail-prepare");
  ASSERT_FALSE(fail_prepare.ok());
  EXPECT_EQ(fail_prepare.error().code, ErrorCode::ProviderUnavailable);
  EXPECT_EQ(fail_prepare.error().message, "upstream down");
  EXPECT_TRUE(fail_prepare.error().retryable);
  EXPECT_EQ(fail_prepare.error().library_id, "lua-stream");
  EXPECT_EQ(fail_prepare.error().capability, "stream_resolve");

  auto seek_true = resolve("seek-true");
  ASSERT_FALSE(seek_true.ok());
  EXPECT_EQ(seek_true.error().code, ErrorCode::Internal);
  EXPECT_NE(seek_true.error().message.find("seek"), std::string::npos);
  EXPECT_EQ(seek_true.error().library_id, "lua-stream");
  EXPECT_EQ(seek_true.error().capability, "stream_resolve");

  auto seek_fallback = resolve("seek-fallback");
  ASSERT_TRUE(seek_fallback.ok());
  const auto &fallback_metadata = seek_fallback.value().metadata;
  EXPECT_EQ(fallback_metadata.mime_type, "audio/nonseek");
  EXPECT_EQ(fallback_metadata.size_bytes, 7);
  EXPECT_FALSE(fallback_metadata.seekable);
  ASSERT_TRUE(fallback_metadata.etag.has_value());
  EXPECT_EQ(*fallback_metadata.etag, "etag-1");
  EXPECT_EQ(fallback_metadata.bitrate_kbps, 64);
  EXPECT_NE(seek_fallback.value().stream, nullptr);
  std::byte buffer[8];
  auto eof = seek_fallback.value().stream->read(ByteSpan(buffer, sizeof(buffer)));
  ASSERT_TRUE(eof.ok());
  EXPECT_EQ(eof.value(), 0u);

  auto bad_reader = resolve("bad-reader");
  ASSERT_FALSE(bad_reader.ok());
  EXPECT_EQ(bad_reader.error().code, ErrorCode::InvalidRequest);
  EXPECT_EQ(bad_reader.error().library_id, "lua-stream");
  EXPECT_EQ(bad_reader.error().capability, "stream_resolve");

  auto missing_reader = resolve("missing-reader");
  ASSERT_FALSE(missing_reader.ok());
  EXPECT_EQ(missing_reader.error().code, ErrorCode::InvalidRequest);
  EXPECT_EQ(missing_reader.error().library_id, "lua-stream");
  EXPECT_EQ(missing_reader.error().capability, "stream_resolve");

  auto closed_reader = resolve("closed-reader");
  ASSERT_FALSE(closed_reader.ok());
  EXPECT_EQ(closed_reader.error().code, ErrorCode::InvalidRequest);
  EXPECT_NE(closed_reader.error().message.find("已关闭"), std::string::npos);
  EXPECT_EQ(closed_reader.error().library_id, "lua-stream");
  EXPECT_EQ(closed_reader.error().capability, "stream_resolve");

  host.close();
}

TEST(PluginMediaModuleTest,
     ArtworkReadRequiresBothCallbacksAndRegistersCapabilities) {
  TempTree tree;
  tree.add_plugin("01-good", "good", artwork_plugin(R"(
    return { owner = owner, kind = "primary", width = 300, height = 200 }
  )", R"(
    return { metadata = {} }
  )"));
  tree.add_plugin("02-no-provider", "bad-provider", R"(
function setup(host, settings)
  local ok, err = host.register_library({
    id = "missing-provider",
    capabilities = { host.enums.capability_id.artwork_read },
    artwork_location = function(ref, intent, ctx) return { metadata = {} } end,
  })
  if not ok then return false, tostring(err) end
end
)");
  tree.add_plugin("03-no-bytes", "bad-bytes", R"(
function setup(host, settings)
  local ok, err = host.register_library({
    id = "missing-bytes",
    capabilities = { host.enums.capability_id.artwork_read },
    get_artwork = function(owner, ctx) return { owner = owner } end,
  })
  if not ok then return false, tostring(err) end
end
)");
  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  ASSERT_EQ(result.value().plugins.size(), 1u);
  ASSERT_EQ(result.value().errors.size(), 2u);
  EXPECT_TRUE(has_error_containing(result.value(), "get_artwork"))
      << result.value().errors[0];
  EXPECT_TRUE(has_error_containing(result.value(), "artwork_location"))
      << result.value().errors[1];
  EXPECT_FALSE(registry->find("missing-provider").has_value());
  EXPECT_FALSE(registry->find("missing-bytes").has_value());

  auto library = registry->library("lua-artwork");
  ASSERT_NE(library, nullptr);
  auto capabilities = library->capabilities();
  auto artwork_capability = capabilities.find(CapabilityId::ArtworkRead);
  ASSERT_TRUE(artwork_capability.has_value());
  EXPECT_TRUE(artwork_capability->get().supported);
  EXPECT_TRUE(artwork_capability->get().available);
  EXPECT_TRUE(library->capability<ArtworkProvider>().has_value());
  EXPECT_TRUE(library->capability<ArtworkBytes>().has_value());

  host.close();
}

TEST(PluginMediaModuleTest, ArtworkProviderReturnsRefAndValidatesOwner) {
  TempTree tree;
  tree.add_plugin("demo", "demo", artwork_plugin(R"(
    if owner.entity_id == "track-1" then
      return {
        owner = { library_id = "lua-artwork", entity_type = host.enums.entity_type.album, entity_id = "album-1" },
        kind = "",
        width = 300,
        height = 200,
      }
    end
    if owner.entity_id == "default-kind" then
      return { owner = owner }
    end
    if owner.entity_id == "missing" then
      return nil, { code = host.enums.error_code.not_found, message = "no cover" }
    end
    if owner.entity_id == "bare-nil" then
      return nil
    end
    if owner.entity_id == "bad-owner" then
      return { owner = { library_id = "other", entity_type = host.enums.entity_type.album, entity_id = "x" } }
    end
    if owner.entity_id == "non-table" then
      return "bad"
    end
    return { owner = owner }
  )", R"(
    return { metadata = {} }
  )"));
  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  auto library = registry->library("lua-artwork");
  ASSERT_NE(library, nullptr);
  auto provider_opt = library->capability<ArtworkProvider>();
  ASSERT_TRUE(provider_opt.has_value());
  auto &provider = provider_opt->get();

  CallContext ctx;
  ctx.cancel = std::make_shared<RequestCancel>();

  auto normalized = provider.get_artwork(
      SourceRef{"lua-artwork", EntityType::Track, "track-1"}, ctx);
  ASSERT_TRUE(normalized.ok());
  EXPECT_EQ(normalized.value().owner.library_id, "lua-artwork");
  EXPECT_EQ(normalized.value().owner.entity_type, EntityType::Album);
  EXPECT_EQ(normalized.value().owner.entity_id, "album-1");
  EXPECT_EQ(normalized.value().kind, "primary");
  ASSERT_TRUE(normalized.value().width.has_value());
  ASSERT_TRUE(normalized.value().height.has_value());
  EXPECT_EQ(*normalized.value().width, 300);
  EXPECT_EQ(*normalized.value().height, 200);

  auto default_kind = provider.get_artwork(
      SourceRef{"lua-artwork", EntityType::Artist, "default-kind"}, ctx);
  ASSERT_TRUE(default_kind.ok());
  EXPECT_EQ(default_kind.value().kind, "primary");
  EXPECT_FALSE(default_kind.value().width.has_value());
  EXPECT_FALSE(default_kind.value().height.has_value());

  auto missing = provider.get_artwork(
      SourceRef{"lua-artwork", EntityType::Album, "missing"}, ctx);
  ASSERT_FALSE(missing.ok());
  EXPECT_EQ(missing.error().code, ErrorCode::NotFound);
  EXPECT_EQ(missing.error().message, "no cover");
  EXPECT_EQ(missing.error().library_id, "lua-artwork");
  EXPECT_EQ(missing.error().capability, "artwork_read");

  auto bare_nil = provider.get_artwork(
      SourceRef{"lua-artwork", EntityType::Album, "bare-nil"}, ctx);
  ASSERT_FALSE(bare_nil.ok());
  EXPECT_EQ(bare_nil.error().code, ErrorCode::InvalidRequest);
  EXPECT_EQ(bare_nil.error().library_id, "lua-artwork");
  EXPECT_EQ(bare_nil.error().capability, "artwork_read");

  auto bad_owner = provider.get_artwork(
      SourceRef{"lua-artwork", EntityType::Album, "bad-owner"}, ctx);
  ASSERT_FALSE(bad_owner.ok());
  EXPECT_EQ(bad_owner.error().code, ErrorCode::InvalidRequest);
  EXPECT_EQ(bad_owner.error().library_id, "lua-artwork");
  EXPECT_EQ(bad_owner.error().capability, "artwork_read");

  auto non_table = provider.get_artwork(
      SourceRef{"lua-artwork", EntityType::Album, "non-table"}, ctx);
  ASSERT_FALSE(non_table.ok());
  EXPECT_EQ(non_table.error().code, ErrorCode::InvalidRequest);
  EXPECT_EQ(non_table.error().library_id, "lua-artwork");
  EXPECT_EQ(non_table.error().capability, "artwork_read");

  auto foreign = provider.get_artwork(
      SourceRef{"other", EntityType::Track, "track-1"}, ctx);
  ASSERT_FALSE(foreign.ok());
  EXPECT_EQ(foreign.error().code, ErrorCode::InvalidRequest);
  EXPECT_EQ(foreign.error().library_id, "lua-artwork");
  EXPECT_EQ(foreign.error().capability, "artwork_read");

  auto empty_id = provider.get_artwork(
      SourceRef{"lua-artwork", EntityType::Album, ""}, ctx);
  ASSERT_FALSE(empty_id.ok());
  EXPECT_EQ(empty_id.error().code, ErrorCode::InvalidRequest);
  EXPECT_EQ(empty_id.error().library_id, "lua-artwork");
  EXPECT_EQ(empty_id.error().capability, "artwork_read");

  CallContext stopped;
  stopped.cancel = std::make_shared<RequestCancel>();
  stopped.cancel->cancel(media_library::StopReason::ClientGone);
  auto cancelled = provider.get_artwork(
      SourceRef{"lua-artwork", EntityType::Track, "track-1"}, stopped);
  ASSERT_FALSE(cancelled.ok());
  EXPECT_EQ(cancelled.error().code, ErrorCode::Cancelled);
  EXPECT_EQ(cancelled.error().message, "client disconnected");
  EXPECT_EQ(cancelled.error().library_id, "lua-artwork");
  EXPECT_EQ(cancelled.error().capability, "artwork_read");

  host.close();
}

TEST(PluginMediaModuleTest, ArtworkLocationMetadataOnlyDefaultsAndContract) {
  TempTree tree;
  tree.add_plugin("demo", "demo", artwork_plugin(R"(
    return { owner = owner }
  )", R"(
    if intent ~= host.enums.stream_intent.metadata_only then
      return nil, { code = host.enums.error_code.invalid_request, message = "unexpected intent " .. tostring(intent) }
    end
    if ref.owner.entity_id == "fields" then
      if ref.kind ~= "primary" or ref.width ~= 300 or ref.height ~= 200 then
        return nil, { code = host.enums.error_code.invalid_request, message = "bad artwork table" }
      end
      return {
        metadata = {
          mime_type = "image/png",
          size_bytes = 123,
          seekable = false,
          etag = "etag-1",
          bitrate_kbps = 64,
          quality = "lossless",
          restrictions = { { code = host.enums.restriction_code.auth_required, message = "login" } },
        },
      }
    end
    if ref.owner.entity_id == "defaults" then
      return { metadata = {} }
    end
    if ref.owner.entity_id == "with-reader" then
      return { metadata = {}, reader = host.bytes.reader("x") }
    end
    if ref.owner.entity_id == "missing-metadata" then
      return {}
    end
    if ref.owner.entity_id == "bad-size" then
      return { metadata = { size_bytes = -2 } }
    end
    if ref.owner.entity_id == "script-error" then
      return nil, { code = host.enums.error_code.provider_unavailable, message = "upstream unavailable", retryable = true }
    end
    return nil, { code = host.enums.error_code.invalid_request, message = "unknown case" }
  )"));
  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  auto library = registry->library("lua-artwork");
  ASSERT_NE(library, nullptr);
  auto bytes_opt = library->capability<ArtworkBytes>();
  ASSERT_TRUE(bytes_opt.has_value());
  auto &bytes = bytes_opt->get();

  CallContext ctx;
  ctx.cancel = std::make_shared<RequestCancel>();

  ArtworkRef fields_ref;
  fields_ref.owner = SourceRef{"lua-artwork", EntityType::Album, "fields"};
  fields_ref.kind = "primary";
  fields_ref.width = 300;
  fields_ref.height = 200;
  auto fields = bytes.artwork_location(fields_ref, StreamIntent::MetadataOnly, ctx);
  ASSERT_TRUE(fields.ok());
  EXPECT_EQ(fields.value().metadata.owner, fields_ref.owner);
  EXPECT_EQ(fields.value().metadata.mime_type, "image/png");
  EXPECT_EQ(fields.value().metadata.size_bytes, 123);
  EXPECT_FALSE(fields.value().metadata.seekable);
  ASSERT_TRUE(fields.value().metadata.etag.has_value());
  EXPECT_EQ(*fields.value().metadata.etag, "etag-1");
  EXPECT_EQ(fields.value().metadata.bitrate_kbps, 0);
  EXPECT_TRUE(fields.value().metadata.quality.empty());
  EXPECT_TRUE(fields.value().metadata.restrictions.empty());
  EXPECT_EQ(fields.value().stream, nullptr);

  ArtworkRef defaults_ref;
  defaults_ref.owner = SourceRef{"lua-artwork", EntityType::Artist, "defaults"};
  defaults_ref.kind = "primary";
  auto defaults =
      bytes.artwork_location(defaults_ref, StreamIntent::MetadataOnly, ctx);
  ASSERT_TRUE(defaults.ok());
  EXPECT_EQ(defaults.value().metadata.owner, defaults_ref.owner);
  EXPECT_EQ(defaults.value().metadata.mime_type, "image/jpeg");
  EXPECT_EQ(defaults.value().metadata.size_bytes, -1);
  EXPECT_FALSE(defaults.value().metadata.seekable);
  EXPECT_FALSE(defaults.value().metadata.etag.has_value());
  EXPECT_EQ(defaults.value().stream, nullptr);

  auto with_reader = bytes.artwork_location(
      ArtworkRef{SourceRef{"lua-artwork", EntityType::Album, "with-reader"},
                 "primary", std::nullopt, std::nullopt},
      StreamIntent::MetadataOnly, ctx);
  ASSERT_FALSE(with_reader.ok());
  EXPECT_EQ(with_reader.error().code, ErrorCode::InvalidRequest);
  EXPECT_EQ(with_reader.error().library_id, "lua-artwork");
  EXPECT_EQ(with_reader.error().capability, "artwork_read");

  auto missing_metadata = bytes.artwork_location(
      ArtworkRef{
          SourceRef{"lua-artwork", EntityType::Album, "missing-metadata"},
          "primary", std::nullopt, std::nullopt},
      StreamIntent::MetadataOnly, ctx);
  ASSERT_FALSE(missing_metadata.ok());
  EXPECT_EQ(missing_metadata.error().code, ErrorCode::InvalidRequest);
  EXPECT_EQ(missing_metadata.error().library_id, "lua-artwork");
  EXPECT_EQ(missing_metadata.error().capability, "artwork_read");

  auto bad_size = bytes.artwork_location(
      ArtworkRef{SourceRef{"lua-artwork", EntityType::Album, "bad-size"},
                 "primary", std::nullopt, std::nullopt},
      StreamIntent::MetadataOnly, ctx);
  ASSERT_FALSE(bad_size.ok());
  EXPECT_EQ(bad_size.error().code, ErrorCode::InvalidRequest);
  EXPECT_EQ(bad_size.error().library_id, "lua-artwork");
  EXPECT_EQ(bad_size.error().capability, "artwork_read");

  auto script_error = bytes.artwork_location(
      ArtworkRef{SourceRef{"lua-artwork", EntityType::Album, "script-error"},
                 "primary", std::nullopt, std::nullopt},
      StreamIntent::MetadataOnly, ctx);
  ASSERT_FALSE(script_error.ok());
  EXPECT_EQ(script_error.error().code, ErrorCode::ProviderUnavailable);
  EXPECT_EQ(script_error.error().message, "upstream unavailable");
  EXPECT_TRUE(script_error.error().retryable);
  EXPECT_EQ(script_error.error().library_id, "lua-artwork");
  EXPECT_EQ(script_error.error().capability, "artwork_read");

  auto foreign = bytes.artwork_location(
      ArtworkRef{SourceRef{"other", EntityType::Album, "fields"}, "primary",
                 std::nullopt, std::nullopt},
      StreamIntent::MetadataOnly, ctx);
  ASSERT_FALSE(foreign.ok());
  EXPECT_EQ(foreign.error().code, ErrorCode::InvalidRequest);
  EXPECT_EQ(foreign.error().library_id, "lua-artwork");
  EXPECT_EQ(foreign.error().capability, "artwork_read");

  CallContext stopped;
  stopped.cancel = std::make_shared<RequestCancel>();
  stopped.cancel->cancel(media_library::StopReason::ClientGone);
  auto cancelled = bytes.artwork_location(
      fields_ref, StreamIntent::MetadataOnly, stopped);
  ASSERT_FALSE(cancelled.ok());
  EXPECT_EQ(cancelled.error().code, ErrorCode::Cancelled);
  EXPECT_EQ(cancelled.error().message, "client disconnected");
  EXPECT_EQ(cancelled.error().library_id, "lua-artwork");
  EXPECT_EQ(cancelled.error().capability, "artwork_read");

  host.close();
}

TEST(PluginMediaModuleTest, ArtworkLocationOpenStreamTransfersReaderAndValidates) {
  TempTree tree;
  tree.add_plugin("demo", "demo", artwork_plugin(R"(
    return { owner = owner }
  )", R"(
    if intent ~= host.enums.stream_intent.open_stream then
      return nil, { code = host.enums.error_code.invalid_request, message = "unexpected intent" }
    end
    local id = ref.owner.entity_id
    if id == "reader" then
      return {
        metadata = { mime_type = "image/webp" },
        reader = host.bytes.reader("hello"),
      }
    end
    if id == "reader-info" then
      return { metadata = {}, reader = host.non_seekable_reader() }
    end
    if id == "plain" then
      return { metadata = {}, reader = host.plain_reader() }
    end
    if id == "fail-prepare" then
      return { metadata = {}, reader = host.failing_prepare_reader() }
    end
    if id == "seek-true" then
      return { metadata = { seekable = true }, reader = host.non_seekable_reader() }
    end
    if id == "abort-seek" then
      return { metadata = { seekable = true }, reader = host.abort_tracking_reader() }
    end
    if id == "bad-reader" then
      return { metadata = {}, reader = 42 }
    end
    if id == "missing-reader" then
      return { metadata = {} }
    end
    if id == "closed-reader" then
      local reader = host.bytes.reader("x")
      reader:close()
      return { metadata = {}, reader = reader }
    end
    if id == "script-error" then
      return nil, { code = host.enums.error_code.provider_unavailable, message = "upstream unavailable", retryable = true }
    end
    return nil, { code = host.enums.error_code.invalid_request, message = "unknown case" }
  )"));
  auto registry = media_library::make_library_registry();
  PluginHost host(stream_host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  auto library = registry->library("lua-artwork");
  ASSERT_NE(library, nullptr);
  auto bytes_opt = library->capability<ArtworkBytes>();
  ASSERT_TRUE(bytes_opt.has_value());
  auto &bytes = bytes_opt->get();
  CallContext ctx;
  ctx.cancel = std::make_shared<RequestCancel>();

  AbortTrackingReader::aborted.store(0);
  auto resolve = [&](const std::string &id) {
    ArtworkRef ref;
    ref.owner = SourceRef{"lua-artwork", EntityType::Album, id};
    ref.kind = "primary";
    return bytes.artwork_location(ref, StreamIntent::OpenStream, ctx);
  };

  auto reader_result = resolve("reader");
  ASSERT_TRUE(reader_result.ok());
  const auto &reader_metadata = reader_result.value().metadata;
  EXPECT_EQ(reader_metadata.owner.entity_id, "reader");
  EXPECT_EQ(reader_metadata.mime_type, "image/webp");
  EXPECT_EQ(reader_metadata.size_bytes, 5);
  EXPECT_TRUE(reader_metadata.seekable);
  EXPECT_FALSE(reader_metadata.etag.has_value());
  ASSERT_NE(reader_result.value().stream, nullptr);
  std::byte buffer[16];
  auto first = reader_result.value().stream->read(ByteSpan(buffer, sizeof(buffer)));
  ASSERT_TRUE(first.ok());
  ASSERT_EQ(first.value(), 5u);
  EXPECT_EQ(std::string(reinterpret_cast<const char *>(buffer), first.value()),
            "hello");
  auto *seekable = musicd::io::as_seekable(reader_result.value().stream.get());
  ASSERT_NE(seekable, nullptr);
  ASSERT_TRUE(seekable->seek(0).ok());
  auto second = reader_result.value().stream->read(ByteSpan(buffer, sizeof(buffer)));
  ASSERT_TRUE(second.ok());
  ASSERT_EQ(second.value(), 5u);
  EXPECT_EQ(std::string(reinterpret_cast<const char *>(buffer), second.value()),
            "hello");
  reader_result.value().stream.reset();

  auto reader_info = resolve("reader-info");
  ASSERT_TRUE(reader_info.ok());
  EXPECT_EQ(reader_info.value().metadata.mime_type, "audio/nonseek");
  EXPECT_EQ(reader_info.value().metadata.size_bytes, 7);
  EXPECT_FALSE(reader_info.value().metadata.seekable);
  ASSERT_TRUE(reader_info.value().metadata.etag.has_value());
  EXPECT_EQ(*reader_info.value().metadata.etag, "etag-1");
  EXPECT_NE(reader_info.value().stream, nullptr);

  auto plain = resolve("plain");
  ASSERT_FALSE(plain.ok());
  EXPECT_EQ(plain.error().code, ErrorCode::Internal);
  EXPECT_NE(plain.error().message.find("流元数据"), std::string::npos);
  EXPECT_EQ(plain.error().library_id, "lua-artwork");
  EXPECT_EQ(plain.error().capability, "artwork_read");

  auto fail_prepare = resolve("fail-prepare");
  ASSERT_FALSE(fail_prepare.ok());
  EXPECT_EQ(fail_prepare.error().code, ErrorCode::ProviderUnavailable);
  EXPECT_EQ(fail_prepare.error().message, "upstream down");
  EXPECT_TRUE(fail_prepare.error().retryable);
  EXPECT_EQ(fail_prepare.error().library_id, "lua-artwork");
  EXPECT_EQ(fail_prepare.error().capability, "artwork_read");

  auto seek_true = resolve("seek-true");
  ASSERT_FALSE(seek_true.ok());
  EXPECT_EQ(seek_true.error().code, ErrorCode::Internal);
  EXPECT_NE(seek_true.error().message.find("seek"), std::string::npos);
  EXPECT_EQ(seek_true.error().library_id, "lua-artwork");
  EXPECT_EQ(seek_true.error().capability, "artwork_read");

  auto abort_seek = resolve("abort-seek");
  ASSERT_FALSE(abort_seek.ok());
  EXPECT_EQ(abort_seek.error().code, ErrorCode::Internal);
  EXPECT_NE(abort_seek.error().message.find("seek"), std::string::npos);
  EXPECT_EQ(abort_seek.error().library_id, "lua-artwork");
  EXPECT_EQ(abort_seek.error().capability, "artwork_read");
  EXPECT_EQ(AbortTrackingReader::aborted.load(), 1);

  auto bad_reader = resolve("bad-reader");
  ASSERT_FALSE(bad_reader.ok());
  EXPECT_EQ(bad_reader.error().code, ErrorCode::InvalidRequest);
  EXPECT_EQ(bad_reader.error().library_id, "lua-artwork");
  EXPECT_EQ(bad_reader.error().capability, "artwork_read");

  auto missing_reader = resolve("missing-reader");
  ASSERT_FALSE(missing_reader.ok());
  EXPECT_EQ(missing_reader.error().code, ErrorCode::InvalidRequest);
  EXPECT_EQ(missing_reader.error().library_id, "lua-artwork");
  EXPECT_EQ(missing_reader.error().capability, "artwork_read");

  auto closed_reader = resolve("closed-reader");
  ASSERT_FALSE(closed_reader.ok());
  EXPECT_EQ(closed_reader.error().code, ErrorCode::InvalidRequest);
  EXPECT_NE(closed_reader.error().message.find("已关闭"), std::string::npos);
  EXPECT_EQ(closed_reader.error().library_id, "lua-artwork");
  EXPECT_EQ(closed_reader.error().capability, "artwork_read");

  auto script_error = resolve("script-error");
  ASSERT_FALSE(script_error.ok());
  EXPECT_EQ(script_error.error().code, ErrorCode::ProviderUnavailable);
  EXPECT_EQ(script_error.error().message, "upstream unavailable");
  EXPECT_TRUE(script_error.error().retryable);
  EXPECT_EQ(script_error.error().library_id, "lua-artwork");
  EXPECT_EQ(script_error.error().capability, "artwork_read");

  host.close();
}

TEST(PluginMediaModuleTest, ArtworkReleaseCallbacksClearsBothCallbacks) {
  TempTree tree;
  tree.add_plugin("demo", "demo", artwork_plugin(R"(
    return { owner = owner }
  )", R"(
    return { metadata = {} }
  )"));
  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  auto library = registry->library("lua-artwork");
  ASSERT_NE(library, nullptr);
  auto lua_library = dynamic_cast<LuaLibrary *>(library.get());
  ASSERT_NE(lua_library, nullptr);
  auto provider_opt = library->capability<ArtworkProvider>();
  auto bytes_opt = library->capability<ArtworkBytes>();
  ASSERT_TRUE(provider_opt.has_value());
  ASSERT_TRUE(bytes_opt.has_value());
  CallContext ctx;
  ctx.cancel = std::make_shared<RequestCancel>();

  lua_library->release_callbacks();

  auto provider_result = provider_opt->get().get_artwork(
      SourceRef{"lua-artwork", EntityType::Track, "track-1"}, ctx);
  ASSERT_FALSE(provider_result.ok());
  EXPECT_EQ(provider_result.error().code, ErrorCode::Internal);
  EXPECT_EQ(provider_result.error().library_id, "lua-artwork");
  EXPECT_EQ(provider_result.error().capability, "artwork_read");

  ArtworkRef ref;
  ref.owner = SourceRef{"lua-artwork", EntityType::Track, "track-1"};
  ref.kind = "primary";
  auto bytes_result = bytes_opt->get().artwork_location(
      ref, StreamIntent::MetadataOnly, ctx);
  ASSERT_FALSE(bytes_result.ok());
  EXPECT_EQ(bytes_result.error().code, ErrorCode::Internal);
  EXPECT_EQ(bytes_result.error().library_id, "lua-artwork");
  EXPECT_EQ(bytes_result.error().capability, "artwork_read");

  host.close();
}

TEST(PluginMediaModuleTest, LyricsReadRequiresCallbackAndRegistersCapabilities) {
  TempTree tree;
  tree.add_plugin("lyrics", "lyrics", lyrics_plugin(R"(
    return {
      modes = { host.enums.lyrics_mode.unsynced },
      lines = { { items = { { kind = host.enums.lyric_item_kind.text, text = "hi" } } } },
    }
  )"));
  tree.add_plugin("missing", "missing", R"(
    function setup(host, settings)
      local ok, err = host.register_library({
        id = "missing-lyrics",
        capabilities = { host.enums.capability_id.lyrics_read },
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
  EXPECT_TRUE(has_error_containing(result.value(), "get_lyrics"));
  EXPECT_FALSE(registry->find("missing-lyrics").has_value());

  auto library = registry->library("lua-lyrics");
  ASSERT_NE(library, nullptr);
  auto capability = library->capabilities().find(CapabilityId::LyricsRead);
  ASSERT_TRUE(capability.has_value());
  EXPECT_TRUE(capability->get().supported);
  EXPECT_TRUE(capability->get().available);
  EXPECT_TRUE(library->capability<LyricsProvider>().has_value());

  host.close();
}

TEST(PluginMediaModuleTest, LyricsProviderParsesAllFieldsAndDerivesPlainText) {
  TempTree tree;
  tree.add_plugin("demo", "demo", lyrics_plugin(R"(
    return {
      track = { library_id = "wrong", entity_type = host.enums.entity_type.track, entity_id = "wrong" },
      language = "zh-CN",
      unknown_top = 123,
      modes = { host.enums.lyrics_mode.line_synced, host.enums.lyrics_mode.has_translation, host.enums.lyrics_mode.has_romanization, host.enums.lyrics_mode.has_background },
      lines = {
        {
          start_ms = 1000,
          end_ms = 5000,
          items = {
            { kind = host.enums.lyric_item_kind.text, text = "Hello " },
            { kind = host.enums.lyric_item_kind.word, text = "world", start_ms = 1000, end_ms = 1500 },
            {
              kind = host.enums.lyric_item_kind.ruby,
              ruby = {
                base = "漢",
                texts = { { text = "かん", start_ms = 1600, end_ms = 1800 } },
              },
            },
            {
              kind = host.enums.lyric_item_kind.background,
              start_ms = 2000,
              end_ms = 3000,
              children = {
                { kind = host.enums.lyric_item_kind.word, text = "bg", start_ms = 2000, end_ms = 2500 },
              },
            },
            {
              kind = host.enums.lyric_item_kind.translation,
              text = "你好",
              lang = "zh-CN",
              children = {
                { kind = host.enums.lyric_item_kind.word, text = "ni", start_ms = 1000, end_ms = 1200 },
              },
            },
            { kind = host.enums.lyric_item_kind.romanization, text = "ni hao" },
          },
        },
        {
          start_ms = 5000,
          items = { { kind = host.enums.lyric_item_kind.text, text = "Second" } },
        },
      },
    }
  )"));
  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  auto library = registry->library("lua-lyrics");
  ASSERT_NE(library, nullptr);
  auto provider_opt = library->capability<LyricsProvider>();
  ASSERT_TRUE(provider_opt.has_value());
  CallContext ctx;
  ctx.cancel = std::make_shared<RequestCancel>();

  const TrackRef ref{"lua-lyrics", EntityType::Track, "track-1"};
  auto lyrics_result = provider_opt->get().get_lyrics(ref, ctx);
  ASSERT_TRUE(lyrics_result.ok())
      << (lyrics_result.ok() ? "" : lyrics_result.error().message);
  const Lyrics &lyrics = lyrics_result.value();
  EXPECT_EQ(lyrics.track.library_id, "lua-lyrics");
  EXPECT_EQ(lyrics.track.entity_type, EntityType::Track);
  EXPECT_EQ(lyrics.track.entity_id, "track-1");
  ASSERT_TRUE(lyrics.language.has_value());
  EXPECT_EQ(*lyrics.language, "zh-CN");
  ASSERT_EQ(lyrics.modes.size(), 4u);
  EXPECT_EQ(lyrics.modes[0], LyricsMode::LineSynced);
  EXPECT_EQ(lyrics.modes[1], LyricsMode::HasTranslation);
  EXPECT_EQ(lyrics.modes[2], LyricsMode::HasRomanization);
  EXPECT_EQ(lyrics.modes[3], LyricsMode::HasBackground);
  ASSERT_TRUE(lyrics.plain_text.has_value());
  EXPECT_EQ(*lyrics.plain_text, "Hello world漢\nSecond");

  ASSERT_EQ(lyrics.lines.size(), 2u);
  const LyricLine &line = lyrics.lines[0];
  ASSERT_TRUE(line.start_ms.has_value());
  EXPECT_EQ(*line.start_ms, 1000);
  ASSERT_TRUE(line.end_ms.has_value());
  EXPECT_EQ(*line.end_ms, 5000);
  ASSERT_EQ(line.items.size(), 6u);
  EXPECT_EQ(line.items[0].kind, LyricItemKind::Text);
  EXPECT_EQ(line.items[0].text, "Hello ");
  EXPECT_EQ(line.items[1].kind, LyricItemKind::Word);
  EXPECT_EQ(line.items[1].text, "world");
  ASSERT_TRUE(line.items[1].start_ms.has_value());
  EXPECT_EQ(*line.items[1].start_ms, 1000);
  ASSERT_TRUE(line.items[1].end_ms.has_value());
  EXPECT_EQ(*line.items[1].end_ms, 1500);
  EXPECT_EQ(line.items[2].kind, LyricItemKind::Ruby);
  EXPECT_EQ(line.items[2].ruby.base, "漢");
  ASSERT_EQ(line.items[2].ruby.texts.size(), 1u);
  EXPECT_EQ(line.items[2].ruby.texts[0].text, "かん");
  EXPECT_EQ(line.items[2].ruby.texts[0].start_ms, 1600);
  ASSERT_TRUE(line.items[2].ruby.texts[0].end_ms.has_value());
  EXPECT_EQ(*line.items[2].ruby.texts[0].end_ms, 1800);
  EXPECT_EQ(line.items[3].kind, LyricItemKind::Background);
  ASSERT_EQ(line.items[3].children.size(), 1u);
  EXPECT_EQ(line.items[3].children[0].text, "bg");
  EXPECT_EQ(line.items[4].kind, LyricItemKind::Translation);
  EXPECT_EQ(line.items[4].text, "你好");
  ASSERT_TRUE(line.items[4].lang.has_value());
  EXPECT_EQ(*line.items[4].lang, "zh-CN");
  ASSERT_EQ(line.items[4].children.size(), 1u);
  EXPECT_EQ(line.items[4].children[0].text, "ni");
  EXPECT_EQ(line.items[5].kind, LyricItemKind::Romanization);
  EXPECT_EQ(line.items[5].text, "ni hao");
  EXPECT_TRUE(line.items[5].children.empty());

  host.close();
}

TEST(PluginMediaModuleTest, LyricsProviderValidatesModes) {
  TempTree tree;
  tree.add_plugin("demo", "demo", lyrics_plugin(R"(
    local lines = { { items = { { kind = host.enums.lyric_item_kind.text, text = "x" } } } }
    local id = ref.entity_id
    if id == "missing" then
      return { lines = lines }
    end
    if id == "unknown" then
      return { modes = { host.enums.lyrics_mode.line_synced, "bogus" }, lines = lines }
    end
    if id == "duplicate" then
      return { modes = { host.enums.lyrics_mode.line_synced, host.enums.lyrics_mode.line_synced }, lines = lines }
    end
    if id == "two-timing" then
      return { modes = { host.enums.lyrics_mode.word_synced, host.enums.lyrics_mode.line_synced }, lines = lines }
    end
    if id == "no-timing" then
      return { modes = { host.enums.lyrics_mode.has_translation }, lines = lines }
    end
    return { modes = { host.enums.lyrics_mode.unsynced, host.enums.lyrics_mode.has_background }, lines = lines }
  )"));
  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  auto library = registry->library("lua-lyrics");
  ASSERT_NE(library, nullptr);
  auto provider_opt = library->capability<LyricsProvider>();
  ASSERT_TRUE(provider_opt.has_value());
  CallContext ctx;
  ctx.cancel = std::make_shared<RequestCancel>();
  auto call = [&](const std::string &id) {
    return provider_opt->get().get_lyrics(
        TrackRef{"lua-lyrics", EntityType::Track, id}, ctx);
  };

  for (const char *id : {"missing", "unknown", "duplicate", "two-timing",
                         "no-timing"}) {
    auto bad = call(id);
    ASSERT_FALSE(bad.ok()) << id;
    EXPECT_EQ(bad.error().code, ErrorCode::InvalidRequest) << id;
    EXPECT_EQ(bad.error().library_id, "lua-lyrics") << id;
    EXPECT_EQ(bad.error().capability, "lyrics_read") << id;
  }
  auto ok = call("ok");
  ASSERT_TRUE(ok.ok()) << (ok.ok() ? "" : ok.error().message);
  EXPECT_FALSE(ok.value().modes.empty());

  host.close();
}

TEST(PluginMediaModuleTest, LyricsProviderValidatesItemsAndStructure) {
  TempTree tree;
  tree.add_plugin("demo", "demo", lyrics_plugin(R"(
    local id = ref.entity_id
    if id == "missing-lines" then return { modes = { host.enums.lyrics_mode.unsynced } } end
    if id == "empty-lines" then return { modes = { host.enums.lyrics_mode.unsynced }, lines = {} } end
    if id == "bad-line" then return { modes = { host.enums.lyrics_mode.unsynced }, lines = { 42 } } end
    if id == "missing-items" then return { modes = { host.enums.lyrics_mode.unsynced }, lines = { {} } } end
    if id == "bad-kind" then
      return { modes = { host.enums.lyrics_mode.unsynced }, lines = { { items = { { kind = "bogus" } } } } }
    end
    if id == "word-no-start" then
      return { modes = { host.enums.lyrics_mode.word_synced }, lines = { { items = { { kind = host.enums.lyric_item_kind.word, text = "x" } } } } }
    end
    if id == "text-no-text" then
      return { modes = { host.enums.lyrics_mode.unsynced }, lines = { { items = { { kind = host.enums.lyric_item_kind.text } } } } }
    end
    if id == "ruby-no-base" then
      return { modes = { host.enums.lyrics_mode.unsynced }, lines = { { items = { { kind = host.enums.lyric_item_kind.ruby, ruby = { texts = {} } } } } } }
    end
    if id == "ruby-no-start" then
      return { modes = { host.enums.lyrics_mode.unsynced }, lines = { { items = { { kind = host.enums.lyric_item_kind.ruby, ruby = { base = "a", texts = { { text = "a" } } } } } } } }
    end
    if id == "bg-no-children" then
      return { modes = { host.enums.lyrics_mode.unsynced }, lines = { { items = { { kind = host.enums.lyric_item_kind.background } } } } }
    end
    if id == "bad-lang" then
      return { modes = { host.enums.lyrics_mode.unsynced }, lines = { { items = { { kind = host.enums.lyric_item_kind.text, text = "x", lang = 1 } } } } }
    end
    if id == "bad-plain" then
      return { modes = { host.enums.lyrics_mode.unsynced }, plain_text = 1, lines = { { items = { { kind = host.enums.lyric_item_kind.text, text = "x" } } } } }
    end
    if id == "bad-language" then
      return { modes = { host.enums.lyrics_mode.unsynced }, language = 1, lines = { { items = { { kind = host.enums.lyric_item_kind.text, text = "x" } } } } }
    end
    if id == "translation-default" then
      return {
        modes = { host.enums.lyrics_mode.unsynced },
        lines = {
          {
            items = {
              { kind = host.enums.lyric_item_kind.translation },
              {
                kind = host.enums.lyric_item_kind.romanization,
                children = { { kind = host.enums.lyric_item_kind.word, text = "w", start_ms = 0 } },
              },
            },
          },
        },
      }
    end
    return {
      modes = { host.enums.lyrics_mode.unsynced },
      language = "",
      plain_text = "",
      unknown = true,
      lines = {
        {
          items = {
            { kind = host.enums.lyric_item_kind.text, text = "", children = "ignored" },
          },
        },
      },
    }
  )"));
  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  auto library = registry->library("lua-lyrics");
  ASSERT_NE(library, nullptr);
  auto provider_opt = library->capability<LyricsProvider>();
  ASSERT_TRUE(provider_opt.has_value());
  CallContext ctx;
  ctx.cancel = std::make_shared<RequestCancel>();
  auto call = [&](const std::string &id) {
    return provider_opt->get().get_lyrics(
        TrackRef{"lua-lyrics", EntityType::Track, id}, ctx);
  };

  for (const char *id : {"missing-lines", "empty-lines", "bad-line",
                         "missing-items", "bad-kind", "word-no-start",
                         "text-no-text", "ruby-no-base", "ruby-no-start",
                         "bg-no-children", "bad-lang", "bad-plain",
                         "bad-language"}) {
    auto bad = call(id);
    ASSERT_FALSE(bad.ok()) << id;
    EXPECT_EQ(bad.error().code, ErrorCode::InvalidRequest) << id;
    EXPECT_EQ(bad.error().library_id, "lua-lyrics") << id;
    EXPECT_EQ(bad.error().capability, "lyrics_read") << id;
  }

  auto empty = call("empty-values");
  ASSERT_TRUE(empty.ok()) << (empty.ok() ? "" : empty.error().message);
  EXPECT_FALSE(empty.value().language.has_value());
  ASSERT_TRUE(empty.value().plain_text.has_value());
  EXPECT_TRUE(empty.value().plain_text->empty());
  ASSERT_EQ(empty.value().lines.size(), 1u);
  ASSERT_EQ(empty.value().lines[0].items.size(), 1u);
  EXPECT_EQ(empty.value().lines[0].items[0].kind, LyricItemKind::Text);
  EXPECT_TRUE(empty.value().lines[0].items[0].text.empty());
  EXPECT_TRUE(empty.value().lines[0].items[0].children.empty());

  auto defaults = call("translation-default");
  ASSERT_TRUE(defaults.ok()) << (defaults.ok() ? "" : defaults.error().message);
  ASSERT_EQ(defaults.value().lines.size(), 1u);
  ASSERT_EQ(defaults.value().lines[0].items.size(), 2u);
  const LyricItem &translation = defaults.value().lines[0].items[0];
  EXPECT_EQ(translation.kind, LyricItemKind::Translation);
  EXPECT_TRUE(translation.text.empty());
  EXPECT_FALSE(translation.lang.has_value());
  EXPECT_TRUE(translation.children.empty());
  const LyricItem &romanization = defaults.value().lines[0].items[1];
  EXPECT_EQ(romanization.kind, LyricItemKind::Romanization);
  EXPECT_TRUE(romanization.text.empty());
  ASSERT_EQ(romanization.children.size(), 1u);
  EXPECT_EQ(romanization.children[0].text, "w");
  ASSERT_TRUE(romanization.children[0].start_ms.has_value());
  EXPECT_EQ(*romanization.children[0].start_ms, 0);

  host.close();
}

TEST(PluginMediaModuleTest, LyricsProviderValidatesRefBeforeCallingLua) {
  TempTree tree;
  tree.add_plugin("demo", "demo", lyrics_plugin(R"(
    return {
      modes = { host.enums.lyrics_mode.unsynced },
      lines = { { items = { { kind = host.enums.lyric_item_kind.text, text = "ok" } } } },
    }
  )"));
  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  auto library = registry->library("lua-lyrics");
  ASSERT_NE(library, nullptr);
  auto provider_opt = library->capability<LyricsProvider>();
  ASSERT_TRUE(provider_opt.has_value());
  CallContext ctx;
  ctx.cancel = std::make_shared<RequestCancel>();

  const TrackRef bad_refs[] = {
      TrackRef{"other", EntityType::Track, "track-1"},
      TrackRef{"lua-lyrics", EntityType::Album, "track-1"},
      TrackRef{"lua-lyrics", EntityType::Track, ""},
  };
  for (const TrackRef &ref : bad_refs) {
    auto bad = provider_opt->get().get_lyrics(ref, ctx);
    ASSERT_FALSE(bad.ok());
    EXPECT_EQ(bad.error().code, ErrorCode::InvalidRequest);
    EXPECT_EQ(bad.error().library_id, "lua-lyrics");
    EXPECT_EQ(bad.error().capability, "lyrics_read");
  }

  host.close();
}

TEST(PluginMediaModuleTest, LyricsProviderPreservesScriptErrorsAndHandlesCancel) {
  TempTree tree;
  tree.add_plugin("demo", "demo", lyrics_plugin(R"(
    local id = ref.entity_id
    if id == "not-found" then
      return nil, { code = host.enums.error_code.not_found, message = "no lyrics", retryable = true }
    end
    if id == "unavailable" then
      return nil, { code = host.enums.error_code.provider_unavailable, message = "upstream down", retryable = true }
    end
    if id == "bare-nil" then return nil end
    if id == "bad-return" then return 42 end
    return {
      modes = { host.enums.lyrics_mode.unsynced },
      lines = { { items = { { kind = host.enums.lyric_item_kind.text, text = "ok" } } } },
    }
  )"));
  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  auto library = registry->library("lua-lyrics");
  ASSERT_NE(library, nullptr);
  auto provider_opt = library->capability<LyricsProvider>();
  ASSERT_TRUE(provider_opt.has_value());
  CallContext ctx;
  ctx.cancel = std::make_shared<RequestCancel>();
  auto call = [&](const std::string &id, const CallContext &call_ctx) {
    return provider_opt->get().get_lyrics(
        TrackRef{"lua-lyrics", EntityType::Track, id}, call_ctx);
  };

  auto not_found = call("not-found", ctx);
  ASSERT_FALSE(not_found.ok());
  EXPECT_EQ(not_found.error().code, ErrorCode::NotFound);
  EXPECT_EQ(not_found.error().message, "no lyrics");
  EXPECT_TRUE(not_found.error().retryable);
  EXPECT_EQ(not_found.error().library_id, "lua-lyrics");
  EXPECT_EQ(not_found.error().capability, "lyrics_read");

  auto unavailable = call("unavailable", ctx);
  ASSERT_FALSE(unavailable.ok());
  EXPECT_EQ(unavailable.error().code, ErrorCode::ProviderUnavailable);
  EXPECT_EQ(unavailable.error().message, "upstream down");
  EXPECT_TRUE(unavailable.error().retryable);
  EXPECT_EQ(unavailable.error().library_id, "lua-lyrics");
  EXPECT_EQ(unavailable.error().capability, "lyrics_read");

  for (const char *id : {"bare-nil", "bad-return"}) {
    auto bad = call(id, ctx);
    ASSERT_FALSE(bad.ok()) << id;
    EXPECT_EQ(bad.error().code, ErrorCode::InvalidRequest) << id;
    EXPECT_EQ(bad.error().library_id, "lua-lyrics") << id;
    EXPECT_EQ(bad.error().capability, "lyrics_read") << id;
  }

  CallContext cancelled;
  cancelled.cancel = std::make_shared<RequestCancel>();
  cancelled.cancel->cancel(media_library::StopReason::ClientGone);
  auto stop = call("ok", cancelled);
  ASSERT_FALSE(stop.ok());
  EXPECT_EQ(stop.error().code, ErrorCode::Cancelled);
  EXPECT_EQ(stop.error().message, "client disconnected");
  EXPECT_EQ(stop.error().library_id, "lua-lyrics");
  EXPECT_EQ(stop.error().capability, "lyrics_read");

  host.close();
}

TEST(PluginMediaModuleTest, LyricsReleaseCallbacksClearsLyricsCallback) {
  TempTree tree;
  tree.add_plugin("demo", "demo", lyrics_plugin(R"(
    return {
      modes = { host.enums.lyrics_mode.unsynced },
      lines = { { items = { { kind = host.enums.lyric_item_kind.text, text = "ok" } } } },
    }
  )"));
  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  auto library = registry->library("lua-lyrics");
  ASSERT_NE(library, nullptr);
  auto lua_library = dynamic_cast<LuaLibrary *>(library.get());
  ASSERT_NE(lua_library, nullptr);
  auto provider_opt = library->capability<LyricsProvider>();
  ASSERT_TRUE(provider_opt.has_value());
  CallContext ctx;
  ctx.cancel = std::make_shared<RequestCancel>();

  lua_library->release_callbacks();

  auto released = provider_opt->get().get_lyrics(
      TrackRef{"lua-lyrics", EntityType::Track, "track-1"}, ctx);
  ASSERT_FALSE(released.ok());
  EXPECT_EQ(released.error().code, ErrorCode::Internal);
  EXPECT_EQ(released.error().library_id, "lua-lyrics");
  EXPECT_EQ(released.error().capability, "lyrics_read");

  host.close();
}

TEST(PluginMediaModuleTest, InfoReadRequiresBothCallbacksAndRegistersCapability) {
  TempTree tree;
  tree.add_plugin("good", "good", info_plugin(R"(
    return { description = "album bio" }
  )", R"(
    return { description = "artist bio" }
  )"));
  tree.add_plugin("missing-album", "missing-album", R"(
    function setup(host, settings)
      local ok, err = host.register_library({
        id = "missing-album",
        capabilities = { host.enums.capability_id.info_read },
        get_artist_info = function(ref, ctx) return { description = "x" } end,
      })
      if not ok then return false, tostring(err) end
    end
  )");
  tree.add_plugin("missing-artist", "missing-artist", R"(
    function setup(host, settings)
      local ok, err = host.register_library({
        id = "missing-artist",
        capabilities = { host.enums.capability_id.info_read },
        get_album_info = function(ref, ctx) return { description = "x" } end,
      })
      if not ok then return false, tostring(err) end
    end
  )");
  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  ASSERT_EQ(result.value().plugins.size(), 1u);
  ASSERT_EQ(result.value().errors.size(), 2u);
  EXPECT_TRUE(has_error_containing(result.value(), "get_album_info"));
  EXPECT_TRUE(has_error_containing(result.value(), "get_artist_info"));
  EXPECT_FALSE(registry->find("missing-album").has_value());
  EXPECT_FALSE(registry->find("missing-artist").has_value());

  auto library = registry->library("lua-info");
  ASSERT_NE(library, nullptr);
  auto capability = library->capabilities().find(CapabilityId::InfoRead);
  ASSERT_TRUE(capability.has_value());
  EXPECT_TRUE(capability->get().supported);
  EXPECT_TRUE(capability->get().available);
  EXPECT_TRUE(library->capability<InfoProvider>().has_value());

  host.close();
}

TEST(PluginMediaModuleTest, InfoProviderParsesDescriptionsAndPreservesRequestRef) {
  TempTree tree;
  tree.add_plugin("demo", "demo", info_plugin(R"(
    local id = ref.entity_id
    if id == "missing" then return { unknown = 1 } end
    if id == "nil-desc" then return { description = nil } end
    if id == "empty-desc" then
      return {
        description = "",
        extra = "ignored",
        ref = { library_id = "wrong", entity_type = host.enums.entity_type.album, entity_id = "wrong" },
      }
    end
    return {
      description = "  line1\nline2\n",
      ref = { library_id = "wrong", entity_type = host.enums.entity_type.album, entity_id = "wrong" },
    }
  )", R"(
    local id = ref.entity_id
    if id == "empty-desc" then return { description = "", unknown = true } end
    return {
      description = "artist bio",
      ref = { library_id = "wrong", entity_type = host.enums.entity_type.artist, entity_id = "wrong" },
    }
  )"));
  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  auto library = registry->library("lua-info");
  ASSERT_NE(library, nullptr);
  auto provider_opt = library->capability<InfoProvider>();
  ASSERT_TRUE(provider_opt.has_value());
  auto &provider = provider_opt->get();
  CallContext ctx;
  ctx.cancel = std::make_shared<RequestCancel>();

  auto album = provider.get_album_info(
      media_library::AlbumRef{"lua-info", EntityType::Album, "album-1"}, ctx);
  ASSERT_TRUE(album.ok()) << (album.ok() ? "" : album.error().message);
  EXPECT_EQ(album.value().description, "  line1\nline2\n");
  EXPECT_EQ(album.value().ref.library_id, "lua-info");
  EXPECT_EQ(album.value().ref.entity_type, EntityType::Album);
  EXPECT_EQ(album.value().ref.entity_id, "album-1");

  for (const char *id : {"missing", "nil-desc", "empty-desc"}) {
    auto empty = provider.get_album_info(
        media_library::AlbumRef{"lua-info", EntityType::Album, id}, ctx);
    ASSERT_TRUE(empty.ok()) << id;
    EXPECT_TRUE(empty.value().description.empty()) << id;
    EXPECT_EQ(empty.value().ref.entity_id, id) << id;
  }

  auto artist = provider.get_artist_info(
      SourceRef{"lua-info", EntityType::Artist, "artist-1"}, ctx);
  ASSERT_TRUE(artist.ok()) << (artist.ok() ? "" : artist.error().message);
  EXPECT_EQ(artist.value().description, "artist bio");
  EXPECT_EQ(artist.value().ref.library_id, "lua-info");
  EXPECT_EQ(artist.value().ref.entity_type, EntityType::Artist);
  EXPECT_EQ(artist.value().ref.entity_id, "artist-1");

  auto album_artist = provider.get_artist_info(
      SourceRef{"lua-info", EntityType::AlbumArtist, "aa-1"}, ctx);
  ASSERT_TRUE(album_artist.ok())
      << (album_artist.ok() ? "" : album_artist.error().message);
  EXPECT_EQ(album_artist.value().description, "artist bio");
  EXPECT_EQ(album_artist.value().ref.entity_type, EntityType::AlbumArtist);
  EXPECT_EQ(album_artist.value().ref.entity_id, "aa-1");

  auto empty_artist = provider.get_artist_info(
      SourceRef{"lua-info", EntityType::Artist, "empty-desc"}, ctx);
  ASSERT_TRUE(empty_artist.ok())
      << (empty_artist.ok() ? "" : empty_artist.error().message);
  EXPECT_TRUE(empty_artist.value().description.empty());

  host.close();
}

TEST(PluginMediaModuleTest, InfoProviderRejectsMalformedResults) {
  TempTree tree;
  tree.add_plugin("demo", "demo", info_plugin(R"(
    local id = ref.entity_id
    if id == "bad-desc" then return { description = 42 } end
    if id == "bad-table" then return { description = {} } end
    if id == "bare-nil" then return nil end
    if id == "non-table" then return "bad" end
    return { description = "ok" }
  )", R"(
    local id = ref.entity_id
    if id == "bad-desc" then return { description = true } end
    if id == "bare-nil" then return nil end
    if id == "non-table" then return 7 end
    return { description = "ok" }
  )"));
  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  auto library = registry->library("lua-info");
  ASSERT_NE(library, nullptr);
  auto provider_opt = library->capability<InfoProvider>();
  ASSERT_TRUE(provider_opt.has_value());
  auto &provider = provider_opt->get();
  CallContext ctx;
  ctx.cancel = std::make_shared<RequestCancel>();

  for (const char *id : {"bad-desc", "bad-table", "bare-nil", "non-table"}) {
    auto bad = provider.get_album_info(
        media_library::AlbumRef{"lua-info", EntityType::Album, id}, ctx);
    ASSERT_FALSE(bad.ok()) << id;
    EXPECT_EQ(bad.error().code, ErrorCode::InvalidRequest) << id;
    EXPECT_EQ(bad.error().library_id, "lua-info") << id;
    EXPECT_EQ(bad.error().capability, "info_read") << id;
  }
  for (const char *id : {"bad-desc", "bare-nil", "non-table"}) {
    auto bad = provider.get_artist_info(
        SourceRef{"lua-info", EntityType::Artist, id}, ctx);
    ASSERT_FALSE(bad.ok()) << id;
    EXPECT_EQ(bad.error().code, ErrorCode::InvalidRequest) << id;
    EXPECT_EQ(bad.error().library_id, "lua-info") << id;
    EXPECT_EQ(bad.error().capability, "info_read") << id;
  }

  host.close();
}

TEST(PluginMediaModuleTest, InfoProviderValidatesRefsBeforeCallingLua) {
  TempTree tree;
  tree.add_plugin("demo", "demo", info_plugin(R"(
    error("callback should not run")
  )", R"(
    error("callback should not run")
  )"));
  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  auto library = registry->library("lua-info");
  ASSERT_NE(library, nullptr);
  auto provider_opt = library->capability<InfoProvider>();
  ASSERT_TRUE(provider_opt.has_value());
  auto &provider = provider_opt->get();
  CallContext ctx;
  ctx.cancel = std::make_shared<RequestCancel>();

  const media_library::AlbumRef bad_albums[] = {
      media_library::AlbumRef{"other", EntityType::Album, "album-1"},
      media_library::AlbumRef{"lua-info", EntityType::Artist, "album-1"},
      media_library::AlbumRef{"lua-info", EntityType::Track, "album-1"},
      media_library::AlbumRef{"lua-info", EntityType::Album, ""},
  };
  for (const auto &ref : bad_albums) {
    auto bad = provider.get_album_info(ref, ctx);
    ASSERT_FALSE(bad.ok());
    EXPECT_EQ(bad.error().code, ErrorCode::InvalidRequest);
    EXPECT_EQ(bad.error().library_id, "lua-info");
    EXPECT_EQ(bad.error().capability, "info_read");
  }
  const SourceRef bad_artists[] = {
      SourceRef{"other", EntityType::Artist, "artist-1"},
      SourceRef{"lua-info", EntityType::Track, "artist-1"},
      SourceRef{"lua-info", EntityType::Album, "artist-1"},
      SourceRef{"lua-info", EntityType::Artist, ""},
  };
  for (const auto &ref : bad_artists) {
    auto bad = provider.get_artist_info(ref, ctx);
    ASSERT_FALSE(bad.ok());
    EXPECT_EQ(bad.error().code, ErrorCode::InvalidRequest);
    EXPECT_EQ(bad.error().library_id, "lua-info");
    EXPECT_EQ(bad.error().capability, "info_read");
  }

  host.close();
}

TEST(PluginMediaModuleTest, InfoProviderPreservesScriptErrorsAndHandlesStop) {
  TempTree tree;
  tree.add_plugin("demo", "demo", info_plugin(R"(
    local id = ref.entity_id
    if id == "not-found" then
      return nil, { code = host.enums.error_code.not_found, message = "no album info", retryable = true }
    end
    if id == "throw" then error("boom") end
    return { description = "ok" }
  )", R"(
    local id = ref.entity_id
    if id == "unavailable" then
      return nil, { code = host.enums.error_code.provider_unavailable, message = "upstream down", retryable = true }
    end
    if id == "throw" then error("boom") end
    return { description = "ok" }
  )"));
  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  auto library = registry->library("lua-info");
  ASSERT_NE(library, nullptr);
  auto provider_opt = library->capability<InfoProvider>();
  ASSERT_TRUE(provider_opt.has_value());
  auto &provider = provider_opt->get();
  CallContext ctx;
  ctx.cancel = std::make_shared<RequestCancel>();

  auto not_found = provider.get_album_info(
      media_library::AlbumRef{"lua-info", EntityType::Album, "not-found"}, ctx);
  ASSERT_FALSE(not_found.ok());
  EXPECT_EQ(not_found.error().code, ErrorCode::NotFound);
  EXPECT_EQ(not_found.error().message, "no album info");
  EXPECT_TRUE(not_found.error().retryable);
  EXPECT_EQ(not_found.error().library_id, "lua-info");
  EXPECT_EQ(not_found.error().capability, "info_read");

  auto unavailable = provider.get_artist_info(
      SourceRef{"lua-info", EntityType::Artist, "unavailable"}, ctx);
  ASSERT_FALSE(unavailable.ok());
  EXPECT_EQ(unavailable.error().code, ErrorCode::ProviderUnavailable);
  EXPECT_EQ(unavailable.error().message, "upstream down");
  EXPECT_TRUE(unavailable.error().retryable);
  EXPECT_EQ(unavailable.error().library_id, "lua-info");
  EXPECT_EQ(unavailable.error().capability, "info_read");

  auto album_throw = provider.get_album_info(
      media_library::AlbumRef{"lua-info", EntityType::Album, "throw"}, ctx);
  ASSERT_FALSE(album_throw.ok());
  EXPECT_EQ(album_throw.error().code, ErrorCode::Internal);
  EXPECT_EQ(album_throw.error().library_id, "lua-info");
  EXPECT_EQ(album_throw.error().capability, "info_read");

  auto artist_throw = provider.get_artist_info(
      SourceRef{"lua-info", EntityType::Artist, "throw"}, ctx);
  ASSERT_FALSE(artist_throw.ok());
  EXPECT_EQ(artist_throw.error().code, ErrorCode::Internal);
  EXPECT_EQ(artist_throw.error().library_id, "lua-info");
  EXPECT_EQ(artist_throw.error().capability, "info_read");

  CallContext stopped;
  stopped.cancel = std::make_shared<RequestCancel>();
  stopped.cancel->cancel(media_library::StopReason::ClientGone);
  auto album_stop = provider.get_album_info(
      media_library::AlbumRef{"lua-info", EntityType::Album, "throw"}, stopped);
  ASSERT_FALSE(album_stop.ok());
  EXPECT_EQ(album_stop.error().code, ErrorCode::Cancelled);
  EXPECT_EQ(album_stop.error().message, "client disconnected");
  EXPECT_EQ(album_stop.error().library_id, "lua-info");
  EXPECT_EQ(album_stop.error().capability, "info_read");
  auto artist_stop = provider.get_artist_info(
      SourceRef{"lua-info", EntityType::Artist, "throw"}, stopped);
  ASSERT_FALSE(artist_stop.ok());
  EXPECT_EQ(artist_stop.error().code, ErrorCode::Cancelled);
  EXPECT_EQ(artist_stop.error().message, "client disconnected");
  EXPECT_EQ(artist_stop.error().library_id, "lua-info");
  EXPECT_EQ(artist_stop.error().capability, "info_read");

  host.close();
}

TEST(PluginMediaModuleTest, InfoReleaseCallbacksClearsBothInfoCallbacks) {
  TempTree tree;
  tree.add_plugin("demo", "demo", info_plugin(R"(
    return { description = "album bio" }
  )", R"(
    return { description = "artist bio" }
  )"));
  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  auto library = registry->library("lua-info");
  ASSERT_NE(library, nullptr);
  auto lua_library = dynamic_cast<LuaLibrary *>(library.get());
  ASSERT_NE(lua_library, nullptr);
  auto provider_opt = library->capability<InfoProvider>();
  ASSERT_TRUE(provider_opt.has_value());
  CallContext ctx;
  ctx.cancel = std::make_shared<RequestCancel>();

  lua_library->release_callbacks();

  auto album = provider_opt->get().get_album_info(
      media_library::AlbumRef{"lua-info", EntityType::Album, "album-1"}, ctx);
  ASSERT_FALSE(album.ok());
  EXPECT_EQ(album.error().code, ErrorCode::Internal);
  EXPECT_EQ(album.error().library_id, "lua-info");
  EXPECT_EQ(album.error().capability, "info_read");

  auto artist = provider_opt->get().get_artist_info(
      SourceRef{"lua-info", EntityType::Artist, "artist-1"}, ctx);
  ASSERT_FALSE(artist.ok());
  EXPECT_EQ(artist.error().code, ErrorCode::Internal);
  EXPECT_EQ(artist.error().library_id, "lua-info");
  EXPECT_EQ(artist.error().capability, "info_read");

  host.close();
}

TEST(PluginMediaModuleTest, SearchRequiresCallbackAndRegistersCapability) {
  TempTree tree;
  tree.add_plugin("01-good", "good", search_plugin(R"(
    return { items = {} }
  )"));
  tree.add_plugin("02-missing", "missing", R"(
function setup(host, settings)
  local ok, err = host.register_library({
    id = "missing-search",
    capabilities = { host.enums.capability_id.search },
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
  EXPECT_TRUE(has_error_containing(result.value(), "search"));
  EXPECT_FALSE(registry->find("missing-search").has_value());

  auto library = registry->library("lua-search");
  ASSERT_NE(library, nullptr);
  auto state = library->capabilities().find(CapabilityId::Search);
  ASSERT_TRUE(state.has_value());
  EXPECT_TRUE(state->get().supported);
  EXPECT_TRUE(state->get().available);
  EXPECT_TRUE(library->capability<Searcher>().has_value());

  host.close();
}

TEST(PluginMediaModuleTest, SearchBuildsQueryTableAndParsesHits) {
  TempTree tree;
  tree.add_plugin("01-search", "search", search_plugin(R"(
    if query.text == "" then
      assert(query.library_id == "lua-search")
      assert(#query.types == 3)
      assert(query.types[1] == host.enums.entity_type.track)
      assert(query.types[2] == host.enums.entity_type.album)
      assert(query.types[3] == host.enums.entity_type.artist)
      assert(#query.artists == 0)
      assert(#query.album_artists == 0)
      assert(query.limit == 50)
      assert(query.offset == 0)
      assert(query.cursor == nil)
      assert(query.locale == nil)
      assert(query.include_unplayable == false)
      return { items = {} }
    end
    assert(query.text == "full")
    assert(query.library_id == "lua-search")
    assert(#query.types == 2)
    assert(query.types[1] == host.enums.entity_type.track)
    assert(query.types[2] == host.enums.entity_type.album_artist)
    assert(#query.artists == 2)
    assert(query.artists[1] == "A")
    assert(query.artists[2] == "B")
    assert(#query.album_artists == 1)
    assert(query.album_artists[1] == "AA")
    assert(query.limit == 7)
    assert(query.offset == 3)
    assert(query.cursor == "cur-1")
    assert(query.locale == "zh-CN")
    assert(query.include_unplayable == true)
    assert(ctx.locale == "zh-CN")
    assert(not ctx.cancelled())
    local function ref(entity_type, entity_id)
      return {
        library_id = "lua-search",
        entity_type = entity_type,
        entity_id = entity_id,
      }
    end
    return {
      next_cursor = "next-1",
      has_more = true,
      extra = "ignored",
      items = {
        {
          kind = host.enums.entity_type.track,
          ref = ref(host.enums.entity_type.track, "t1"),
          title = "Song",
          subtitle = "Sub",
          artists = {
            { ref = ref(host.enums.entity_type.artist, "a1"), name = "Artist A" },
          },
          album_artists = {
            { ref = ref(host.enums.entity_type.album_artist, "aa1"), name = "Album Artist" },
          },
          album = { ref = ref(host.enums.entity_type.album, "al1"), title = "Album" },
          artwork = {
            owner = ref(host.enums.entity_type.track, "t1"),
            kind = "primary",
            width = 100,
            height = 200,
          },
          duration_ms = 123456,
          playable = false,
          unknown = "ignored",
        },
        { kind = host.enums.entity_type.album, ref = ref(host.enums.entity_type.album, "al2"), title = "Album Only" },
        {
          kind = host.enums.entity_type.album_artist,
          ref = ref(host.enums.entity_type.album_artist, "aa2"),
          title = "AA Only",
        },
        { kind = host.enums.entity_type.playlist, ref = ref(host.enums.entity_type.playlist, "p1"), title = "PL" },
      },
    }
  )"));
  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  auto library = registry->library("lua-search");
  ASSERT_NE(library, nullptr);
  auto provider_opt = library->capability<Searcher>();
  ASSERT_TRUE(provider_opt.has_value());
  auto &provider = provider_opt->get();
  CallContext ctx;
  ctx.cancel = std::make_shared<RequestCancel>();
  ctx.locale = "zh-CN";

  SearchQuery defaults;
  auto empty = provider.search(defaults, ctx);
  ASSERT_TRUE(empty.ok()) << (empty.ok() ? "" : empty.error().message);
  EXPECT_TRUE(empty.value().items.empty());
  EXPECT_FALSE(empty.value().has_more);
  EXPECT_FALSE(empty.value().next_cursor.has_value());

  SearchQuery query;
  query.text = "full";
  query.types = {EntityType::Track, EntityType::AlbumArtist};
  query.artists = {"A", "B"};
  query.album_artists = {"AA"};
  query.page.limit = 7;
  query.page.offset = 3;
  query.page.cursor = "cur-1";
  query.locale = "zh-CN";
  query.include_unplayable = true;
  auto page = provider.search(query, ctx);
  ASSERT_TRUE(page.ok()) << (page.ok() ? "" : page.error().message);
  EXPECT_TRUE(page.value().has_more);
  ASSERT_TRUE(page.value().next_cursor.has_value());
  EXPECT_EQ(*page.value().next_cursor, "next-1");
  ASSERT_EQ(page.value().items.size(), 4u);

  const SearchHit &rich = page.value().items[0];
  EXPECT_EQ(rich.kind, EntityType::Track);
  EXPECT_EQ(rich.ref, (SourceRef{"lua-search", EntityType::Track, "t1"}));
  EXPECT_EQ(rich.title, "Song");
  ASSERT_TRUE(rich.subtitle.has_value());
  EXPECT_EQ(*rich.subtitle, "Sub");
  ASSERT_EQ(rich.artists.size(), 1u);
  EXPECT_EQ(rich.artists[0].ref,
            (SourceRef{"lua-search", EntityType::Artist, "a1"}));
  EXPECT_EQ(rich.artists[0].name, "Artist A");
  ASSERT_EQ(rich.album_artists.size(), 1u);
  EXPECT_EQ(rich.album_artists[0].ref,
            (SourceRef{"lua-search", EntityType::AlbumArtist, "aa1"}));
  EXPECT_EQ(rich.album_artists[0].name, "Album Artist");
  ASSERT_TRUE(rich.album.has_value());
  EXPECT_EQ(rich.album->ref,
            (SourceRef{"lua-search", EntityType::Album, "al1"}));
  EXPECT_EQ(rich.album->title, "Album");
  ASSERT_TRUE(rich.artwork.has_value());
  EXPECT_EQ(rich.artwork->owner,
            (SourceRef{"lua-search", EntityType::Track, "t1"}));
  EXPECT_EQ(rich.artwork->kind, "primary");
  ASSERT_TRUE(rich.artwork->width.has_value());
  EXPECT_EQ(*rich.artwork->width, 100);
  ASSERT_TRUE(rich.artwork->height.has_value());
  EXPECT_EQ(*rich.artwork->height, 200);
  ASSERT_TRUE(rich.duration_ms.has_value());
  EXPECT_EQ(*rich.duration_ms, 123456);
  EXPECT_FALSE(rich.playable);

  const SearchHit &minimal = page.value().items[1];
  EXPECT_EQ(minimal.kind, EntityType::Album);
  EXPECT_EQ(minimal.ref,
            (SourceRef{"lua-search", EntityType::Album, "al2"}));
  EXPECT_EQ(minimal.title, "Album Only");
  EXPECT_FALSE(minimal.subtitle.has_value());
  EXPECT_TRUE(minimal.artists.empty());
  EXPECT_TRUE(minimal.album_artists.empty());
  EXPECT_FALSE(minimal.album.has_value());
  EXPECT_FALSE(minimal.artwork.has_value());
  EXPECT_FALSE(minimal.duration_ms.has_value());
  EXPECT_TRUE(minimal.playable);

  EXPECT_EQ(page.value().items[2].kind, EntityType::AlbumArtist);
  EXPECT_EQ(page.value().items[2].ref,
            (SourceRef{"lua-search", EntityType::AlbumArtist, "aa2"}));
  EXPECT_EQ(page.value().items[3].kind, EntityType::Playlist);
  EXPECT_EQ(page.value().items[3].ref,
            (SourceRef{"lua-search", EntityType::Playlist, "p1"}));

  host.close();
}

TEST(PluginMediaModuleTest, SearchRejectsMalformedResultsAndHits) {
  TempTree tree;
  tree.add_plugin("01-search", "search", search_plugin(R"(
    local function ref(entity_type, entity_id)
      return {
        library_id = "lua-search",
        entity_type = entity_type,
        entity_id = entity_id,
      }
    end
    local function hit(kind, entity_type, entity_id, title)
      return { kind = kind, ref = ref(entity_type, entity_id), title = title }
    end
    if query.text == "bare-nil" then return nil end
    if query.text == "non-table" then return 7 end
    if query.text == "missing-items" then return {} end
    if query.text == "bad-items" then return { items = "x" } end
    if query.text == "bad-has-more" then
      return { items = {}, has_more = "yes" }
    end
    if query.text == "bad-cursor" then
      return { items = {}, next_cursor = 1 }
    end
    if query.text == "bad-kind" then
      return { items = { hit("bogus", host.enums.entity_type.track, "t1", "x") } }
    end
    if query.text == "kind-mismatch" then
      return { items = { hit(host.enums.entity_type.album, host.enums.entity_type.track, "t1", "x") } }
    end
    if query.text == "missing-title" then
      return { items = { { kind = host.enums.entity_type.track, ref = ref(host.enums.entity_type.track, "t1") } } }
    end
    if query.text == "empty-title" then
      return { items = { hit(host.enums.entity_type.track, host.enums.entity_type.track, "t1", "") } }
    end
    if query.text == "foreign-ref" then
      return {
        items = {
          {
            kind = host.enums.entity_type.track,
            ref = {
              library_id = "other",
              entity_type = host.enums.entity_type.track,
              entity_id = "t1",
            },
            title = "x",
          },
        },
      }
    end
    if query.text == "empty-id" then
      return { items = { hit(host.enums.entity_type.track, host.enums.entity_type.track, "", "x") } }
    end
    if query.text == "bad-ref-type" then
      return { items = { hit(host.enums.entity_type.track, "bogus", "t1", "x") } }
    end
    if query.text == "bad-subtitle" then
      local h = hit(host.enums.entity_type.track, host.enums.entity_type.track, "t1", "x")
      h.subtitle = 1
      return { items = { h } }
    end
    if query.text == "bad-playable" then
      local h = hit(host.enums.entity_type.track, host.enums.entity_type.track, "t1", "x")
      h.playable = "yes"
      return { items = { h } }
    end
    if query.text == "bad-artwork" then
      return {
        items = {
          {
            kind = host.enums.entity_type.track,
            ref = ref(host.enums.entity_type.track, "t1"),
            title = "x",
            artwork = {
              owner = {
                library_id = "other",
                entity_type = host.enums.entity_type.track,
                entity_id = "t2",
              },
            },
          },
        },
      }
    end
    if query.text == "bad-artist-link" then
      return {
        items = {
          {
            kind = host.enums.entity_type.track,
            ref = ref(host.enums.entity_type.track, "t1"),
            title = "x",
            artists = {
              { ref = ref(host.enums.entity_type.track, "a1"), name = "A" },
            },
          },
        },
      }
    end
    if query.text == "bad-album" then
      return {
        items = {
          {
            kind = host.enums.entity_type.track,
            ref = ref(host.enums.entity_type.track, "t1"),
            title = "x",
            album = { ref = ref(host.enums.entity_type.track, "al1"), title = "Al" },
          },
        },
      }
    end
    return { items = {} }
  )"));
  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  auto library = registry->library("lua-search");
  ASSERT_NE(library, nullptr);
  auto provider_opt = library->capability<Searcher>();
  ASSERT_TRUE(provider_opt.has_value());
  auto &provider = provider_opt->get();
  CallContext ctx;
  ctx.cancel = std::make_shared<RequestCancel>();

  const char *bad_queries[] = {
      "bare-nil",        "non-table",     "missing-items", "bad-items",
      "bad-has-more",    "bad-cursor",    "bad-kind",      "kind-mismatch",
      "missing-title",   "empty-title",   "foreign-ref",   "empty-id",
      "bad-ref-type",    "bad-subtitle",  "bad-playable",  "bad-artwork",
      "bad-artist-link", "bad-album",
  };
  for (const char *text : bad_queries) {
    SearchQuery query;
    query.text = text;
    auto bad = provider.search(query, ctx);
    ASSERT_FALSE(bad.ok()) << text;
    EXPECT_EQ(bad.error().code, ErrorCode::InvalidRequest) << text;
    EXPECT_EQ(bad.error().library_id, "lua-search") << text;
    EXPECT_EQ(bad.error().capability, "search") << text;
  }

  host.close();
}

TEST(PluginMediaModuleTest, SearchPreservesScriptErrorsAndHandlesStop) {
  TempTree tree;
  tree.add_plugin("01-search", "search", search_plugin(R"(
    if query.text == "not-found" then
      return nil, {
        code = host.enums.error_code.not_found,
        message = "no match",
        retryable = true,
      }
    end
    if query.text == "unavailable" then
      return nil, {
        code = host.enums.error_code.provider_unavailable,
        message = "upstream down",
        retryable = true,
      }
    end
    if query.text == "throw" then error("boom") end
    return { items = {} }
  )"));
  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  auto library = registry->library("lua-search");
  ASSERT_NE(library, nullptr);
  auto provider_opt = library->capability<Searcher>();
  ASSERT_TRUE(provider_opt.has_value());
  auto &provider = provider_opt->get();
  CallContext ctx;
  ctx.cancel = std::make_shared<RequestCancel>();

  SearchQuery not_found_query;
  not_found_query.text = "not-found";
  auto not_found = provider.search(not_found_query, ctx);
  ASSERT_FALSE(not_found.ok());
  EXPECT_EQ(not_found.error().code, ErrorCode::NotFound);
  EXPECT_EQ(not_found.error().message, "no match");
  EXPECT_TRUE(not_found.error().retryable);
  EXPECT_EQ(not_found.error().library_id, "lua-search");
  EXPECT_EQ(not_found.error().capability, "search");

  SearchQuery unavailable_query;
  unavailable_query.text = "unavailable";
  auto unavailable = provider.search(unavailable_query, ctx);
  ASSERT_FALSE(unavailable.ok());
  EXPECT_EQ(unavailable.error().code, ErrorCode::ProviderUnavailable);
  EXPECT_EQ(unavailable.error().message, "upstream down");
  EXPECT_TRUE(unavailable.error().retryable);
  EXPECT_EQ(unavailable.error().library_id, "lua-search");
  EXPECT_EQ(unavailable.error().capability, "search");

  SearchQuery throw_query;
  throw_query.text = "throw";
  auto thrown = provider.search(throw_query, ctx);
  ASSERT_FALSE(thrown.ok());
  EXPECT_EQ(thrown.error().code, ErrorCode::Internal);
  EXPECT_EQ(thrown.error().library_id, "lua-search");
  EXPECT_EQ(thrown.error().capability, "search");

  CallContext stopped;
  stopped.cancel = std::make_shared<RequestCancel>();
  stopped.cancel->cancel(media_library::StopReason::ClientGone);
  auto stopped_result = provider.search(throw_query, stopped);
  ASSERT_FALSE(stopped_result.ok());
  EXPECT_EQ(stopped_result.error().code, ErrorCode::Cancelled);
  EXPECT_EQ(stopped_result.error().message, "client disconnected");
  EXPECT_EQ(stopped_result.error().library_id, "lua-search");
  EXPECT_EQ(stopped_result.error().capability, "search");

  host.close();
}

TEST(PluginMediaModuleTest, SearchReleaseCallbacksClearsSearchCallback) {
  TempTree tree;
  tree.add_plugin("01-search", "search", search_plugin(R"(
    return { items = {} }
  )"));
  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  auto library = registry->library("lua-search");
  ASSERT_NE(library, nullptr);
  auto lua_library = dynamic_cast<LuaLibrary *>(library.get());
  ASSERT_NE(lua_library, nullptr);
  auto provider_opt = library->capability<Searcher>();
  ASSERT_TRUE(provider_opt.has_value());
  CallContext ctx;
  ctx.cancel = std::make_shared<RequestCancel>();

  lua_library->release_callbacks();

  SearchQuery query;
  query.text = "anything";
  auto failed = provider_opt->get().search(query, ctx);
  ASSERT_FALSE(failed.ok());
  EXPECT_EQ(failed.error().code, ErrorCode::Internal);
  EXPECT_EQ(failed.error().library_id, "lua-search");
  EXPECT_EQ(failed.error().capability, "search");

  host.close();
}

TEST(PluginMediaModuleTest, ImageCacheOpenValidatesDescriptorAndNamespace) {
  TempTree tree;
  tree.add_plugin("01-search", "search", search_plugin(R"(
    local function source(ctx)
      return nil, { code = "not_found", message = "missing", retryable = false }
    end
    local descriptor
    if query.text == "bad-resource" then
      descriptor = { resource_id = "other:album:1" }
    elseif query.text == "bad-width" then
      descriptor = { resource_id = "lua-search:album:x", width = 4 }
    elseif query.text == "cancel" then
      local pending = host.image_cache.open(
        { resource_id = "lua-search:album:c" }, source)
      pending:cancel()
      local reader, err = pending:await()
      if reader then
        return nil, { code = "internal", message = "unexpected reader" }
      end
      return nil, err or { code = "cancelled", message = "cancelled" }
    else
      descriptor = { resource_id = "lua-search:album:err" }
    end
    local pending, open_err = host.image_cache.open(descriptor, source)
    if not pending then
      return nil, open_err or { code = "internal", message = "open failed" }
    end
    local reader, err = pending:await()
    if reader then
      return nil, { code = "internal", message = "unexpected reader" }
    end
    return nil, err or { code = "internal", message = "await failed" }
  )"));

  auto registry = media_library::make_library_registry();
  auto options = std::make_shared<media_library::CacheLibraryOptions>();
  options->directory = tree.path() / "cache";
  auto cache = std::make_shared<media_library::CacheLibrary>(*options);
  std::string cache_error;
  ASSERT_TRUE(cache->init(cache_error)) << cache_error;

  PluginHost host(host_options(tree, registry, nullptr, {}, cache));
  auto loaded = host.load_all();
  ASSERT_TRUE(loaded.ok()) << (loaded.ok() ? "" : loaded.error().message);

  auto library = registry->library("lua-search");
  ASSERT_NE(library, nullptr);
  auto provider_opt = library->capability<media_library::Searcher>();
  ASSERT_TRUE(provider_opt.has_value());
  auto &provider = provider_opt->get();

  auto run = [&](std::string text) {
    media_library::SearchQuery query;
    query.text = std::move(text);
    media_library::CallContext ctx;
    ctx.cancel = std::make_shared<media_library::RequestCancel>();
    return provider.search(query, ctx);
  };

  auto bad_resource = run("bad-resource");
  ASSERT_FALSE(bad_resource.ok());
  EXPECT_EQ(bad_resource.error().code, ErrorCode::PermissionDenied);

  auto bad_width = run("bad-width");
  ASSERT_FALSE(bad_width.ok());
  EXPECT_EQ(bad_width.error().code, ErrorCode::InvalidRequest);

  auto cancelled = run("cancel");
  ASSERT_FALSE(cancelled.ok());
  EXPECT_EQ(cancelled.error().code, ErrorCode::Cancelled);

  auto source_error = run("source-error");
  ASSERT_FALSE(source_error.ok());
  EXPECT_EQ(source_error.error().code, ErrorCode::NotFound);

  host.close();
}

TEST(PluginMediaModuleTest, ImageCacheOpenTeesAndHitsCache) {
  TempTree tree;
  tree.add_plugin("01-search", "search", search_plugin(R"(
    local function source(ctx)
      _G.image_cache_source_calls = (_G.image_cache_source_calls or 0) + 1
      return host.bytes.reader("hello")
    end
    local pending, open_err = host.image_cache.open(
      { resource_id = "lua-search:album:shared", width = 64 },
      source, { mime_type = "image/jpeg" })
    if not pending then
      return nil, open_err or { code = "internal", message = "open failed" }
    end
    local reader, await_err = pending:await()
    if not reader then
      return nil, await_err or { code = "internal", message = "await failed" }
    end
    local data, read_err = reader:read(32):await()
    reader:close()
    if data ~= "hello" then
      return nil, {
        code = "internal",
        message = "bad bytes[" .. tostring(data) .. "][" ..
            tostring(read_err and read_err.code) .. "]",
      }
    end
    if (_G.image_cache_source_calls or 0) ~= 1 then
      return nil, { code = "internal", message = "source was called again" }
    end
    return { items = {} }
  )"));

  auto registry = media_library::make_library_registry();
  auto options = std::make_shared<media_library::CacheLibraryOptions>();
  options->directory = tree.path() / "cache";
  auto cache = std::make_shared<media_library::CacheLibrary>(*options);
  std::string cache_error;
  ASSERT_TRUE(cache->init(cache_error)) << cache_error;

  PluginHost host(host_options(tree, registry, nullptr, {}, cache));
  auto loaded = host.load_all();
  ASSERT_TRUE(loaded.ok()) << (loaded.ok() ? "" : loaded.error().message);

  auto library = registry->library("lua-search");
  ASSERT_NE(library, nullptr);
  auto provider_opt = library->capability<media_library::Searcher>();
  ASSERT_TRUE(provider_opt.has_value());
  auto &provider = provider_opt->get();

  auto run = [&](const char *text) {
    media_library::SearchQuery query;
    query.text = text;
    media_library::CallContext ctx;
    ctx.cancel = std::make_shared<media_library::RequestCancel>();
    return provider.search(query, ctx);
  };

  auto first = run("first");
  ASSERT_TRUE(first.ok()) << first.error().message;
  auto second = run("second");
  ASSERT_TRUE(second.ok()) << second.error().message;

  host.close();
}

TEST(PluginMediaModuleTest, ImageCacheOpenWithoutCacheFallsBackToSource) {
  TempTree tree;
  tree.add_plugin("01-search", "search", search_plugin(R"(
    local function source(ctx)
      _G.image_cache_source_calls = (_G.image_cache_source_calls or 0) + 1
      return host.bytes.reader("hello")
    end
    for _ = 1, 2 do
      local pending, open_err = host.image_cache.open(
        { resource_id = "lua-search:album:nocache" }, source)
      if not pending then
        return nil, open_err or { code = "internal", message = "open failed" }
      end
      local reader, await_err = pending:await()
      if not reader then
        return nil, await_err or { code = "internal", message = "await failed" }
      end
      local data = reader:read(32):await()
      reader:close()
      if data ~= "hello" then
        return nil, { code = "internal", message = "bad bytes" }
      end
    end
    if (_G.image_cache_source_calls or 0) ~= 2 then
      return nil, {
        code = "internal",
        message = "source calls:" .. tostring(_G.image_cache_source_calls),
      }
    end
    return { items = {} }
  )"));

  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto loaded = host.load_all();
  ASSERT_TRUE(loaded.ok()) << (loaded.ok() ? "" : loaded.error().message);

  auto library = registry->library("lua-search");
  ASSERT_NE(library, nullptr);
  auto provider_opt = library->capability<media_library::Searcher>();
  ASSERT_TRUE(provider_opt.has_value());
  auto &provider = provider_opt->get();

  media_library::SearchQuery query;
  query.text = "no-cache";
  media_library::CallContext ctx;
  ctx.cancel = std::make_shared<media_library::RequestCancel>();
  auto result = provider.search(query, ctx);
  ASSERT_TRUE(result.ok()) << result.error().message;

  host.close();
}

TEST(PluginMediaModuleTest, PlaylistWriterCallbacksCoverAllMethods) {
  TempTree tree;
  tree.add_plugin("demo", "demo", R"(
local enums
local lib = "lua-writer"
local function ref(kind, id)
  return { library_id = lib, entity_type = kind, entity_id = id }
end
local function create_playlist(name, description, ctx)
  if ctx.locale ~= "zh-CN" or ctx.cancelled() then error("bad ctx") end
  return {
    ref = ref(enums.entity_type.playlist, "new1"),
    name = name,
    description = description,
  }
end
local function rename_playlist(r, name, ctx)
  return { ref = r, name = name }
end
local function update_description(r, description, ctx)
  return { ref = r, name = "keep", description = description }
end
local function delete_playlist(r, ctx)
  if r.entity_id ~= "p1" then error("bad delete ref") end
  return true
end
local function add_tracks(r, tracks, position, ctx)
  local parts = {}
  for i, t in ipairs(tracks) do
    if t.library_id ~= lib or t.entity_type ~= enums.entity_type.track then
      error("bad track")
    end
    parts[#parts + 1] = t.entity_id
  end
  return {
    ref = r,
    name = "[" .. table.concat(parts, ",") .. "]@" .. tostring(position),
  }
end
local function remove_tracks(r, indices, ctx)
  local parts = {}
  for i, v in ipairs(indices) do parts[#parts + 1] = tostring(v) end
  return { ref = r, name = "[" .. table.concat(parts, ",") .. "]" }
end
local function move_track(r, from, to, ctx)
  return { ref = r, name = tostring(from) .. "->" .. tostring(to) }
end
local function clear_playlist(r, ctx)
  return { ref = r, name = "cleared" }
end
function setup(host, settings)
  enums = host.enums
  local ok, err = host.register_library({
    id = lib,
    display_name = "Writer Demo",
    capabilities = { enums.capability_id.playlist_write },
    create_playlist = create_playlist,
    rename_playlist = rename_playlist,
    update_description = update_description,
    delete_playlist = delete_playlist,
    add_tracks = add_tracks,
    remove_tracks = remove_tracks,
    move_track = move_track,
    clear_playlist = clear_playlist,
  })
  if not ok then return false, tostring(err) end
end
)");

  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
  ASSERT_EQ(result.value().plugins.size(), 1u);

  auto library = registry->library("lua-writer");
  ASSERT_NE(library, nullptr);
  auto capabilities = library->capabilities();
  EXPECT_TRUE(capabilities.supports(CapabilityId::PlaylistWrite));
  EXPECT_FALSE(capabilities.supports(CapabilityId::PlaylistRead));
  auto writer_opt = library->capability<media_library::PlaylistWriter>();
  ASSERT_TRUE(writer_opt.has_value());
  auto &writer = writer_opt->get();

  CallContext ctx;
  ctx.cancel = std::make_shared<RequestCancel>();
  ctx.locale = "zh-CN";

  auto created = writer.create_playlist("My List", "desc", ctx);
  ASSERT_TRUE(created.ok()) << created.error().message;
  EXPECT_EQ(created.value().ref.library_id, "lua-writer");
  EXPECT_EQ(created.value().ref.entity_type, EntityType::Playlist);
  EXPECT_EQ(created.value().ref.entity_id, "new1");
  EXPECT_EQ(created.value().name, "My List");
  EXPECT_EQ(created.value().description, "desc");

  const media_library::PlaylistRef p1{"lua-writer", EntityType::Playlist,
                                       "p1"};

  auto renamed = writer.rename_playlist(p1, "Renamed", ctx);
  ASSERT_TRUE(renamed.ok()) << renamed.error().message;
  EXPECT_EQ(renamed.value().ref, p1);
  EXPECT_EQ(renamed.value().name, "Renamed");

  auto described = writer.update_description(p1, "New desc", ctx);
  ASSERT_TRUE(described.ok()) << described.error().message;
  EXPECT_EQ(described.value().ref, p1);
  EXPECT_EQ(described.value().name, "keep");
  EXPECT_EQ(described.value().description, "New desc");

  auto deleted = writer.delete_playlist(p1, ctx);
  ASSERT_TRUE(deleted.ok()) << deleted.error().message;

  const std::vector<media_library::TrackRef> tracks{
      {"lua-writer", EntityType::Track, "t1"},
      {"lua-writer", EntityType::Track, "t2"}};
  auto added = writer.add_tracks(p1, tracks, 3, ctx);
  ASSERT_TRUE(added.ok()) << added.error().message;
  EXPECT_EQ(added.value().name, "[t1,t2]@3");

  auto appended = writer.add_tracks(p1, tracks, std::nullopt, ctx);
  ASSERT_TRUE(appended.ok()) << appended.error().message;
  EXPECT_EQ(appended.value().name, "[t1,t2]@nil");

  auto removed = writer.remove_tracks(p1, {0, 2}, ctx);
  ASSERT_TRUE(removed.ok()) << removed.error().message;
  EXPECT_EQ(removed.value().name, "[1,3]");

  auto removed_empty = writer.remove_tracks(p1, {}, ctx);
  ASSERT_TRUE(removed_empty.ok()) << removed_empty.error().message;
  EXPECT_EQ(removed_empty.value().name, "[]");

  auto moved = writer.move_track(p1, 0, 2, ctx);
  ASSERT_TRUE(moved.ok()) << moved.error().message;
  EXPECT_EQ(moved.value().name, "1->3");

  auto moved_same = writer.move_track(p1, 1, 1, ctx);
  ASSERT_TRUE(moved_same.ok()) << moved_same.error().message;
  EXPECT_EQ(moved_same.value().name, "2->2");

  auto cleared = writer.clear_playlist(p1, ctx);
  ASSERT_TRUE(cleared.ok()) << cleared.error().message;
  EXPECT_EQ(cleared.value().name, "cleared");

  host.close();
}

TEST(PluginMediaModuleTest, PlaylistWriteCapabilityRequiresAllFunctions) {
  TempTree tree;
  tree.add_plugin("01-missing", "missing", R"(
function setup(host, settings)
  local enums = host.enums
  local ok, err = host.register_library({
    id = "missing-writer",
    capabilities = { enums.capability_id.playlist_write },
    create_playlist = function(name, description, ctx)
      return {
        ref = {
          library_id = "missing-writer",
          entity_type = enums.entity_type.playlist,
          entity_id = "p",
        },
        name = name,
      }
    end,
    rename_playlist = function(r, name, ctx) return { ref = r, name = name } end,
    update_description = function(r, description, ctx) return { ref = r, name = "P" } end,
    delete_playlist = function(r, ctx) return true end,
    add_tracks = function(r, tracks, position, ctx) return { ref = r, name = "P" } end,
    remove_tracks = function(r, indices, ctx) return { ref = r, name = "P" } end,
    move_track = function(r, from, to, ctx) return { ref = r, name = "P" } end,
  })
  if not ok then return false, tostring(err) end
end
)");
  tree.add_plugin("02-present", "present", R"(
function setup(host, settings)
  local enums = host.enums
  local function snapshot(r) return { ref = r, name = "P" } end
  local ok, err = host.register_library({
    id = "present-writer",
    capabilities = { enums.capability_id.playlist_write },
    create_playlist = function(name, description, ctx)
      return {
        ref = {
          library_id = "present-writer",
          entity_type = enums.entity_type.playlist,
          entity_id = "p",
        },
        name = name,
      }
    end,
    rename_playlist = function(r, name, ctx) return { ref = r, name = name } end,
    update_description = function(r, description, ctx) return snapshot(r) end,
    delete_playlist = function(r, ctx) return true end,
    add_tracks = function(r, tracks, position, ctx) return snapshot(r) end,
    remove_tracks = function(r, indices, ctx) return snapshot(r) end,
    move_track = function(r, from, to, ctx) return snapshot(r) end,
    clear_playlist = function(r, ctx) return snapshot(r) end,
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
  EXPECT_TRUE(has_error_containing(result.value(), "playlist_write"))
      << result.value().errors[0];
  EXPECT_TRUE(has_error_containing(result.value(), "clear_playlist"))
      << result.value().errors[0];
  EXPECT_FALSE(registry->find("missing-writer").has_value());
  EXPECT_TRUE(registry->find("present-writer").has_value());

  host.close();
}

TEST(PluginMediaModuleTest, PlaylistWriterValidatesInputsAndPropagatesErrors) {
  TempTree tree;
  tree.add_plugin("demo", "demo", R"(
local enums
local lib = "lua-write-err"
local function ref(kind, id)
  return { library_id = lib, entity_type = kind, entity_id = id }
end
local function snapshot(r)
  if r.entity_id == "badref" then
    return { ref = ref(enums.entity_type.playlist, "other"), name = "Wrong" }
  end
  if r.entity_id == "gone" then
    return nil, {
      code = enums.error_code.not_found,
      message = "missing",
      retryable = true,
    }
  end
  return { ref = r, name = "ok" }
end
local function create_playlist(name, description, ctx)
  if name == "deny" then
    return nil, {
      code = enums.error_code.permission_denied,
      message = "denied",
      retryable = false,
    }
  end
  return { ref = ref(enums.entity_type.playlist, "created"), name = name }
end
local function rename_playlist(r, name, ctx) return snapshot(r) end
local function update_description(r, description, ctx) return snapshot(r) end
local function add_tracks(r, tracks, position, ctx) return snapshot(r) end
local function remove_tracks(r, indices, ctx) return snapshot(r) end
local function move_track(r, from, to, ctx) return snapshot(r) end
local function clear_playlist(r, ctx) return snapshot(r) end
local function delete_playlist(r, ctx)
  if r.entity_id == "badret" then return "yes" end
  if r.entity_id == "gone" then
    return nil, {
      code = enums.error_code.not_found,
      message = "missing",
      retryable = true,
    }
  end
  return true
end
function setup(host, settings)
  enums = host.enums
  local ok, err = host.register_library({
    id = lib,
    display_name = "Writer Errors",
    capabilities = { enums.capability_id.playlist_write },
    create_playlist = create_playlist,
    rename_playlist = rename_playlist,
    update_description = update_description,
    delete_playlist = delete_playlist,
    add_tracks = add_tracks,
    remove_tracks = remove_tracks,
    move_track = move_track,
    clear_playlist = clear_playlist,
  })
  if not ok then return false, tostring(err) end
end
)");

  auto registry = media_library::make_library_registry();
  PluginHost host(host_options(tree, registry));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);

  auto library = registry->library("lua-write-err");
  ASSERT_NE(library, nullptr);
  auto writer_opt = library->capability<media_library::PlaylistWriter>();
  ASSERT_TRUE(writer_opt.has_value());
  auto &writer = writer_opt->get();

  CallContext ctx;
  ctx.cancel = std::make_shared<RequestCancel>();

  const media_library::PlaylistRef p1{"lua-write-err", EntityType::Playlist,
                                       "p1"};
  const media_library::PlaylistRef badref{"lua-write-err",
                                           EntityType::Playlist, "badref"};
  const media_library::PlaylistRef gone{"lua-write-err", EntityType::Playlist,
                                        "gone"};
  const media_library::PlaylistRef badret{"lua-write-err",
                                           EntityType::Playlist, "badret"};

  auto expect_invalid = [](const auto &outcome) {
    ASSERT_FALSE(outcome.ok());
    EXPECT_EQ(outcome.error().code, ErrorCode::InvalidRequest);
    EXPECT_EQ(outcome.error().library_id, "lua-write-err");
    EXPECT_EQ(outcome.error().capability, "playlist_write");
  };

  expect_invalid(writer.rename_playlist(
      media_library::PlaylistRef{"other", EntityType::Playlist, "p1"}, "x",
      ctx));
  expect_invalid(writer.rename_playlist(
      media_library::PlaylistRef{"lua-write-err", EntityType::Track, "p1"},
      "x", ctx));
  expect_invalid(writer.rename_playlist(
      media_library::PlaylistRef{"lua-write-err", EntityType::Playlist, ""},
      "x", ctx));
  expect_invalid(writer.delete_playlist(
      media_library::PlaylistRef{"other", EntityType::Playlist, "p1"}, ctx));

  expect_invalid(writer.add_tracks(
      p1, {media_library::TrackRef{"other", EntityType::Track, "t1"}}, 0,
      ctx));
  expect_invalid(writer.add_tracks(
      p1,
      {media_library::TrackRef{"lua-write-err", EntityType::Album, "t1"}}, 0,
      ctx));
  expect_invalid(writer.add_tracks(
      p1, {media_library::TrackRef{"lua-write-err", EntityType::Track, ""}},
      0, ctx));
  auto bad_position = writer.add_tracks(
      p1, {media_library::TrackRef{"lua-write-err", EntityType::Track, "t1"}},
      std::numeric_limits<std::size_t>::max(), ctx);
  expect_invalid(bad_position);
  EXPECT_NE(bad_position.error().message.find("position"), std::string::npos);

  auto bad_indices = writer.remove_tracks(p1, {2, 0}, ctx);
  expect_invalid(bad_indices);
  EXPECT_NE(bad_indices.error().message.find("indices"), std::string::npos);
  auto dup_indices = writer.remove_tracks(p1, {1, 1}, ctx);
  expect_invalid(dup_indices);

  auto bad_move = writer.move_track(
      p1, 0, std::numeric_limits<std::size_t>::max(), ctx);
  expect_invalid(bad_move);

  auto denied = writer.create_playlist("deny", "", ctx);
  ASSERT_FALSE(denied.ok());
  EXPECT_EQ(denied.error().code, ErrorCode::PermissionDenied);
  EXPECT_EQ(denied.error().message, "denied");
  EXPECT_FALSE(denied.error().retryable);
  EXPECT_EQ(denied.error().library_id, "lua-write-err");
  EXPECT_EQ(denied.error().capability, "playlist_write");

  auto mismatch = writer.rename_playlist(badref, "x", ctx);
  expect_invalid(mismatch);
  EXPECT_NE(mismatch.error().message.find("ref"), std::string::npos);

  auto gone_result = writer.clear_playlist(gone, ctx);
  ASSERT_FALSE(gone_result.ok());
  EXPECT_EQ(gone_result.error().code, ErrorCode::NotFound);
  EXPECT_EQ(gone_result.error().message, "missing");
  EXPECT_TRUE(gone_result.error().retryable);
  EXPECT_EQ(gone_result.error().library_id, "lua-write-err");
  EXPECT_EQ(gone_result.error().capability, "playlist_write");

  auto bad_delete = writer.delete_playlist(badret, ctx);
  ASSERT_FALSE(bad_delete.ok());
  EXPECT_EQ(bad_delete.error().code, ErrorCode::InvalidRequest);
  EXPECT_NE(bad_delete.error().message.find("true"), std::string::npos);
  EXPECT_EQ(bad_delete.error().capability, "playlist_write");

  auto gone_delete = writer.delete_playlist(gone, ctx);
  ASSERT_FALSE(gone_delete.ok());
  EXPECT_EQ(gone_delete.error().code, ErrorCode::NotFound);
  EXPECT_EQ(gone_delete.error().message, "missing");
  EXPECT_TRUE(gone_delete.error().retryable);

  CallContext cancelled;
  cancelled.cancel = std::make_shared<RequestCancel>();
  cancelled.cancel->cancel(media_library::StopReason::ClientGone);
  auto stopped = writer.clear_playlist(p1, cancelled);
  ASSERT_FALSE(stopped.ok());
  EXPECT_EQ(stopped.error().code, ErrorCode::Cancelled);
  EXPECT_EQ(stopped.error().library_id, "lua-write-err");
  EXPECT_EQ(stopped.error().capability, "playlist_write");

  auto lua_library = dynamic_cast<LuaLibrary *>(library.get());
  ASSERT_NE(lua_library, nullptr);
  lua_library->release_callbacks();
  auto released = writer.rename_playlist(p1, "x", ctx);
  ASSERT_FALSE(released.ok());
  EXPECT_EQ(released.error().code, ErrorCode::Internal);
  EXPECT_EQ(released.error().library_id, "lua-write-err");
  EXPECT_EQ(released.error().capability, "playlist_write");

  host.close();
}
