// host.library 模块单元测试。
//
// 覆盖四类场景：
//   A 模块原语：list / open / 能力过滤 / 写与搜索的 await 语义 / 句柄关闭；
//   B 真实落库：插件经 host.library 写入的音频字段在临时 SQLite 中可见；
//   C 自调用：插件注册的库在回调里再调用 host.library，不死锁；
//   D 匹配复用：插件先搜索已有艺术家/专辑，再决定复用或新建。
//
// 不读 config.json、不连主库、不访问网络；B/D 使用每个用例独立的临时
// SQLite 文件并跑真实 schema。

#include <gtest/gtest.h>

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "core/error.h"
#include "core/request_cancel.h"
#include "db/db.h"
#include "db/schema.h"
#include "media/domain.h"
#include "media/library.h"
#include "media/registry.h"
#include "media/source_ref.h"
#include "plugin/library/library_module.h"
#include "plugin/media/media_library_module.h"
#include "plugin/plugin_host.h"
#include "providers/local/local_library.h"
#include "support/storage_metadata_test_support.h"

namespace {

namespace fs = std::filesystem;

using media_library::Album;
using media_library::AlbumArtistLink;
using media_library::AlbumCreate;
using media_library::AlbumRef;
using media_library::Artist;
using media_library::ArtistCreate;
using media_library::ArtistLink;
using media_library::ArtistRef;
using media_library::CallContext;
using media_library::CapabilityId;
using media_library::CapabilitySet;
using media_library::CapabilityState;
using media_library::EntityType;
using media_library::Error;
using media_library::ErrorCode;
using media_library::Library;
using media_library::LibraryIdentity;
using media_library::LibraryRegistration;
using media_library::LibraryRegistry;
using media_library::LibraryWriter;
using media_library::LocalLibrary;
using media_library::Page;
using media_library::PlatformKind;
using media_library::Result;
using media_library::SearchHit;
using media_library::SearchQuery;
using media_library::Searcher;
using media_library::SourceRef;
using media_library::Status;
using media_library::Track;
using media_library::TrackCreate;
using media_library::TrackLyricsUpdate;
using media_library::TrackRef;
using media_library::TrackUpdate;

using musicd::plugin::LibraryRegistryModule;
using musicd::plugin::MediaLibraryModule;
using musicd::plugin::PluginHost;
using musicd::plugin::PluginHostModule;

using plugin_storage_metadata_test::TempTree;
using plugin_storage_metadata_test::expect_load_ok;
using plugin_storage_metadata_test::options_for;

constexpr const char *kFakeId = "fake-main";
constexpr const char *kLocalId = "local-main";

// ---------------------------------------------------------------------------
// 假库：只实现本次要验证的能力。

class FakeWriter final : public LibraryWriter {
public:
  explicit FakeWriter(std::string library_id)
      : library_id_(std::move(library_id)) {}

  Result<std::vector<Track>>
  create_tracks(const std::vector<TrackCreate> &inputs,
                const CallContext &) override {
    ++create_track_calls;
    created_tracks = inputs;
    std::vector<Track> out;
    out.reserve(inputs.size());
    for (const auto &input : inputs) {
      Track track;
      track.ref = SourceRef{library_id_, EntityType::Track,
                            input.storage_entity_id};
      track.title = input.title;
      track.track_no = input.track_no;
      track.disc_no = input.disc_no;
      track.duration_ms = input.duration_ms;
      track.audio.bitrate_kbps = input.bitrate;
      track.audio.sample_rate = input.sample_rate;
      track.audio.channels = input.channels;
      track.audio.format = input.format;
      track.audio.size_bytes = input.size_bytes;
      for (const auto &ref : input.artists) {
        track.artists.push_back(ArtistLink{ref, ""});
      }
      if (input.album.has_value()) {
        track.album = media_library::AlbumLink{*input.album, ""};
      }
      out.push_back(std::move(track));
    }
    return Result<std::vector<Track>>::success(std::move(out));
  }

  Result<std::vector<Track>>
  update_tracks(const std::vector<TrackUpdate> &, const CallContext &) override {
    return Result<std::vector<Track>>::success({});
  }

  Status delete_tracks(const std::vector<TrackRef> &,
                       const CallContext &) override {
    return Status::success();
  }

  Result<std::vector<Album>>
  create_albums(const std::vector<AlbumCreate> &inputs,
                const CallContext &) override {
    created_albums = inputs;
    std::vector<Album> out;
    for (const auto &input : inputs) {
      Album album;
      album.ref = SourceRef{library_id_, EntityType::Album,
                            "album-" + std::to_string(out.size() + 1)};
      album.title = input.title;
      album.year = input.year;
      for (const auto &ref : input.album_artists) {
        album.artists.push_back(AlbumArtistLink{ref, ""});
      }
      out.push_back(std::move(album));
    }
    return Result<std::vector<Album>>::success(std::move(out));
  }

  Result<std::vector<Album>>
  update_albums(const std::vector<media_library::AlbumUpdate> &,
                const CallContext &) override {
    return Result<std::vector<Album>>::success({});
  }

  Status delete_albums(const std::vector<AlbumRef> &,
                       const CallContext &) override {
    return Status::success();
  }

  Result<std::vector<Artist>>
  create_artists(const std::vector<ArtistCreate> &inputs,
                 const CallContext &) override {
    created_artists = inputs;
    std::vector<Artist> out;
    for (const auto &input : inputs) {
      Artist artist;
      artist.ref = SourceRef{library_id_, EntityType::Artist,
                             "artist-" + std::to_string(out.size() + 1)};
      artist.name = input.name;
      if (input.sort_name.has_value()) {
        artist.sort_name = *input.sort_name;
      }
      out.push_back(std::move(artist));
    }
    return Result<std::vector<Artist>>::success(std::move(out));
  }

  Result<std::vector<Artist>>
  update_artists(const std::vector<media_library::ArtistUpdate> &,
                 const CallContext &) override {
    return Result<std::vector<Artist>>::success({});
  }

  Status delete_artists(const std::vector<ArtistRef> &,
                        const CallContext &) override {
    return Status::success();
  }

  Result<std::vector<Track>>
  set_track_lyrics(const std::vector<TrackLyricsUpdate> &,
                   const CallContext &) override {
    return Result<std::vector<Track>>::success({});
  }

  std::vector<TrackCreate> created_tracks;
  std::vector<AlbumCreate> created_albums;
  std::vector<ArtistCreate> created_artists;
  int create_track_calls = 0;

private:
  std::string library_id_;
};

class FakeSearcher final : public Searcher {
public:
  Result<Page<SearchHit>> search(const SearchQuery &query,
                                 const CallContext &) override {
    queries.push_back(query);
    return Result<Page<SearchHit>>::success(page);
  }

  Page<SearchHit> page;
  std::vector<SearchQuery> queries;
};

class FakeLibrary final : public Library {
public:
  FakeLibrary(std::string library_id, std::string name, std::string platform,
              std::shared_ptr<LibraryWriter> writer,
              std::shared_ptr<Searcher> searcher)
      : library_id_(std::move(library_id)), name_(std::move(name)),
        platform_(std::move(platform)), has_writer_(writer != nullptr),
        has_search_(searcher != nullptr) {
    if (writer) {
      register_capability<LibraryWriter>(std::move(writer));
    }
    if (searcher) {
      register_capability<Searcher>(std::move(searcher));
    }
  }

  LibraryIdentity identity() const override {
    return LibraryIdentity{library_id_, name_, platform_};
  }

  CapabilitySet capabilities() const override {
    CapabilitySet set;
    auto add = [&set](CapabilityId id, bool supported) {
      CapabilityState state;
      state.id = id;
      state.supported = supported;
      state.available = supported;
      set.items.push_back(std::move(state));
    };
    add(CapabilityId::Search, has_search_);
    add(CapabilityId::LibraryWrite, has_writer_);
    add(CapabilityId::Auth, false);
    return set;
  }

  void close() noexcept override {}

private:
  std::string library_id_;
  std::string name_;
  std::string platform_;
  bool has_writer_ = false;
  bool has_search_ = false;
};

// ---------------------------------------------------------------------------
// A：模块原语

TEST(LibraryRegistryModuleTest, DefaultOptionsAreBounded) {
  const LibraryRegistryModule::Options options;
  EXPECT_EQ(options.threads, 2u);
  EXPECT_EQ(options.queue, 32u);
  EXPECT_EQ(options.max_pending_per_plugin, 16u);
}

TEST(LibraryRegistryModuleTest, ExposesListOpenAndPrimitives) {
  auto writer = std::make_shared<FakeWriter>(kFakeId);
  auto searcher = std::make_shared<FakeSearcher>();
  SearchHit hit;
  hit.kind = EntityType::Artist;
  hit.ref = SourceRef{kFakeId, EntityType::Artist, "hit-1"};
  hit.title = "Fake Hit";
  searcher->page.items.push_back(hit);
  searcher->page.next_cursor = "next-1";
  searcher->page.has_more = true;

  auto library = std::make_shared<FakeLibrary>(kFakeId, "Fake Main", "fake",
                                               writer, searcher);
  auto registry = media_library::make_library_registry();
  LibraryRegistration registration;
  registration.library_id = kFakeId;
  registration.display_name = "Fake Main";
  registration.platform = PlatformKind::Other;
  const auto added = registry->add(library, registration);
  ASSERT_TRUE(added.ok()) << added.error().message;

  TempTree tree;
  tree.add_plugin("lib_plugin", "lib_plugin", R"lua(
  local libs = host.library.list()
  assert(type(libs) == "table", "list 未返回表")
  assert(#libs == 1, "list 数量不符")
  local item = libs[1]
  assert(item.id == "fake-main", "list.id 不符")
  assert(item.name == "Fake Main", "list.name 不符")
  assert(item.platform == "other", "list.platform 不符")
  assert(item.enabled == true, "list.enabled 不符")
  assert(type(item.health) == "string", "list.health 缺失")
  assert(#item.supported >= 2, "list.supported 不足")
  assert(#item.available >= 1, "list.available 不足")

  local missing, merr = host.library.open("missing", {})
  assert(missing == nil and merr.code == "not_found", "open(missing) 结果不符")

  local bad, berr = host.library.open("fake-main", {"no_such_cap"})
  assert(bad == nil and berr.code == "invalid_request", "未知能力未报 invalid_request")

  local auth, aerr = host.library.open("fake-main", {"auth"})
  assert(auth == nil and aerr.code == "unsupported", "不支持的能力未报 unsupported")

  local handle, herr = host.library.open("fake-main", {"search", "library_write", "search"})
  assert(handle ~= nil and herr == nil, "open 失败")
  assert(#handle.capabilities == 2, "能力未去重")
  assert(handle.id == "fake-main" and handle.name == "Fake Main", "句柄身份不符")

  local search_only, serr = host.library.open("fake-main", {"search"})
  assert(search_only ~= nil and serr == nil, "search-only open 失败")
  assert(#search_only.capabilities == 1, "search-only 能力数量不符")
  assert(search_only.create_tracks == nil, "未请求的能力不应暴露方法")
  assert(search_only.search ~= nil, "已请求的能力应暴露方法")

  local pending = handle:create_tracks({
    { storage_entity_id = "audio-1", title = "Song One", duration_ms = 180000,
      bitrate = 320, sample_rate = 44100, channels = 2, format = "flac",
      size_bytes = 12345678, track_no = 3, disc_no = 1 },
  })
  local created, cerr = pending:await()
  assert(created ~= nil and cerr == nil, "create_tracks 失败: " .. tostring(cerr and cerr.message))
  assert(created[1].title == "Song One", "返回标题不符")
  assert(created[1].duration_ms == 180000, "返回时长不符")
  assert(created[1].bitrate == 320 and created[1].sample_rate == 44100, "返回音频字段不符")
  assert(created[1].channels == 2 and created[1].format == "flac", "返回音频字段不符")
  assert(created[1].size_bytes == 12345678, "返回大小不符")

  local again, aerr2 = pending:await()
  assert(again == nil and aerr2.code == "invalid_request", "二次 await 未报 invalid_request")

  local miss, misserr = handle:create_tracks({
    { storage_entity_id = "audio-2", title = "Missing Audio" },
  })
  assert(miss == nil and misserr.code == "invalid_request", "缺失音频字段未报 invalid_request")

  local page, perr = handle:search({ text = "leaf", types = {"artist"} }):await()
  assert(page ~= nil and perr == nil, "search 失败")
  assert(page.has_more == true and page.next_cursor == "next-1", "分页字段不符")
  assert(#page.items == 1 and page.items[1].title == "Fake Hit", "搜索结果不符")
  assert(page.items[1].kind == "artist", "命中类型不符")

  assert(handle:close() == true, "close 应返回 true")
  assert(handle:close() == true, "重复 close 应无副作用")
  local dead, derr = handle:create_tracks({
    { storage_entity_id = "audio-3", title = "Dead", duration_ms = 1,
      bitrate = 1, sample_rate = 1, channels = 1, format = "mp3", size_bytes = 1 },
  })
  assert(dead == nil and derr.code == "cancelled", "close 后的调用未报 cancelled")
  )lua");

  std::vector<std::shared_ptr<PluginHostModule>> modules;
  modules.push_back(std::make_shared<LibraryRegistryModule>(registry));
  PluginHost host(options_for(tree, std::move(modules)));
  expect_load_ok(host);

  ASSERT_EQ(writer->create_track_calls, 1);
  ASSERT_EQ(writer->created_tracks.size(), 1u);
  const auto &input = writer->created_tracks.front();
  EXPECT_EQ(input.storage_entity_id, "audio-1");
  EXPECT_EQ(input.title, "Song One");
  EXPECT_EQ(input.duration_ms, 180000);
  EXPECT_EQ(input.bitrate, 320);
  EXPECT_EQ(input.sample_rate, 44100);
  EXPECT_EQ(input.channels, 2);
  EXPECT_EQ(input.format, "flac");
  EXPECT_EQ(input.size_bytes, 12345678);
  EXPECT_EQ(input.track_no, 3);
  EXPECT_EQ(input.disc_no, 1);

  ASSERT_EQ(searcher->queries.size(), 1u);
  EXPECT_EQ(searcher->queries.front().text, "leaf");
  ASSERT_EQ(searcher->queries.front().types.size(), 1u);
  EXPECT_EQ(searcher->queries.front().types.front(), EntityType::Artist);
}

// ---------------------------------------------------------------------------
// B/D 共用：真实临时 SQLite + LocalLibrary。

class LocalLibraryFixture : public ::testing::Test {
protected:
  void SetUp() override {
    static int counter = 0;
    dir_ = fs::temp_directory_path() /
           ("musicd_library_module_test_" + std::to_string(::getpid()) + "_" +
            std::to_string(++counter));
    fs::remove_all(dir_);
    fs::create_directories(dir_);
    session_ = db::openSqliteSession((dir_ / "library.db").string());
    ASSERT_NE(session_, nullptr);
    session_->exec("PRAGMA foreign_keys=ON");
    schema::migrate(*session_);
    library_ = std::make_shared<LocalLibrary>(
        kLocalId, "Local",
        [this]() -> db::Session & { return *session_; });
    library_->initialize();
  }

  void TearDown() override {
    library_.reset();
    session_.reset();
    std::error_code ec;
    fs::remove_all(dir_, ec);
  }

  std::shared_ptr<LibraryRegistry> registry_with_local() {
    auto registry = media_library::make_library_registry();
    LibraryRegistration registration;
    registration.library_id = kLocalId;
    registration.display_name = "Local";
    registration.platform = PlatformKind::Local;
    const auto added = registry->add(library_, registration);
    EXPECT_TRUE(added.ok()) << added.error().message;
    return registry;
  }

  int count_rows(const std::string &table) {
    const auto result = session_->query("SELECT COUNT(*) FROM " + table, {});
    return static_cast<int>(
        std::get<std::int64_t>(result.rows.front().front().value));
  }

  Artist make_artist(const std::string &name) {
    const auto result =
        library_->create_artists({ArtistCreate{name, std::nullopt}},
                                 CallContext{});
    if (!result.ok()) {
      ADD_FAILURE() << result.error().message;
      return {};
    }
    return result.value().front();
  }

  Album make_album(const std::string &title, const ArtistRef &artist) {
    AlbumCreate input;
    input.title = title;
    input.album_artists.push_back(media_library::as_album_artist_ref(artist));
    const auto result = library_->create_albums({input}, CallContext{});
    if (!result.ok()) {
      ADD_FAILURE() << result.error().message;
      return {};
    }
    return result.value().front();
  }

  fs::path dir_;
  std::unique_ptr<db::Session> session_;
  std::shared_ptr<LocalLibrary> library_;
};

// ---------------------------------------------------------------------------
// B：插件写入的音频字段真实落库。

TEST_F(LocalLibraryFixture, PluginWritePersistsAudioFields) {
  auto registry = registry_with_local();

  TempTree tree;
  tree.add_plugin("local_writer", "local_writer", R"lua(
  local handle, err = host.library.open("local-main", {"library_write"})
  assert(handle ~= nil, "open local-main 失败: " .. tostring(err and err.message))
  local created, cerr = handle:create_tracks({
    { storage_entity_id = "11111111-1111-4111-8111-111111111111", title = "Stored Song",
      duration_ms = 240000, bitrate = 192, sample_rate = 48000, channels = 2,
      format = "mp3", size_bytes = 7654321 },
  }):await()
  assert(created ~= nil and cerr == nil, "create_tracks 失败: " .. tostring(cerr and cerr.message))
  assert(created[1].duration_ms == 240000, "返回时长不符")
  assert(created[1].format == "mp3", "返回格式不符")
  )lua");

  std::vector<std::shared_ptr<PluginHostModule>> modules;
  modules.push_back(std::make_shared<LibraryRegistryModule>(registry));
  PluginHost host(options_for(tree, std::move(modules)));
  expect_load_ok(host);

  const auto rows = session_->query(
      "SELECT duration_ms, bitrate, sample_rate, channels, format, size_bytes,"
      " title FROM track WHERE entity_id = ?",
      {std::string("11111111-1111-4111-8111-111111111111")});
  ASSERT_EQ(rows.rows.size(), 1u);
  EXPECT_EQ(std::get<std::int64_t>(rows.rows[0][0].value), 240000);
  EXPECT_EQ(std::get<std::int64_t>(rows.rows[0][1].value), 192);
  EXPECT_EQ(std::get<std::int64_t>(rows.rows[0][2].value), 48000);
  EXPECT_EQ(std::get<std::int64_t>(rows.rows[0][3].value), 2);
  EXPECT_EQ(std::get<std::string>(rows.rows[0][4].value), "mp3");
  EXPECT_EQ(std::get<std::int64_t>(rows.rows[0][5].value), 7654321);
  EXPECT_EQ(std::get<std::string>(rows.rows[0][6].value), "Stored Song");
}

// ---------------------------------------------------------------------------
// C：插件注册的库在回调里再次使用 host.library，不死锁。

TEST(LibraryRegistryModuleTest, LuaSelfCallDoesNotDeadlock) {
  auto leaf_searcher = std::make_shared<FakeSearcher>();
  SearchHit leaf_hit;
  leaf_hit.kind = EntityType::Artist;
  leaf_hit.ref = SourceRef{"leaf", EntityType::Artist, "leaf-1"};
  leaf_hit.title = "leaf-hit";
  leaf_searcher->page.items.push_back(leaf_hit);

  auto leaf = std::make_shared<FakeLibrary>("leaf", "Leaf", "lua", nullptr,
                                            leaf_searcher);
  auto registry = media_library::make_library_registry();
  LibraryRegistration registration;
  registration.library_id = "leaf";
  registration.display_name = "Leaf";
  registration.platform = PlatformKind::Lua;
  const auto added = registry->add(leaf, registration);
  ASSERT_TRUE(added.ok()) << added.error().message;

  TempTree tree;
  tree.add_plugin("self_plugin", "self_plugin", R"lua(
  local leaf, lerr = host.library.open("leaf", {"search"})
  assert(leaf ~= nil, "open leaf 失败: " .. tostring(lerr and lerr.message))
  local page, perr = leaf:search({ text = "leaf" }):await()
  assert(page ~= nil and perr == nil, "插件直接搜索失败")
  assert(page.items[1].title == "leaf-hit", "leaf 命中标题不符")

  local ok, rerr = host.register_library({
    id = "self",
    display_name = "Self Lua",
    capabilities = { host.enums.capability_id.search },
    priorities = {},
    search = function(query, ctx)
      local handle, err = host.library.open("leaf", {"search"})
      if handle == nil then
        error("nested open 失败: " .. tostring(err and err.message))
      end
      local nested, nerr = handle:search({ text = query.text }):await()
      if nested == nil then
        error("nested search 失败: " .. tostring(nerr and nerr.message))
      end
      local first = nested.items[1]
      return { items = { {
        kind = "artist",
        ref = { library_id = "self", entity_type = "artist",
                entity_id = first.ref.entity_id },
        title = "nested:" .. first.title,
      } } }
    end,
  })
  assert(rerr == nil, "register_library 失败: " .. tostring(rerr and rerr.message))
  )lua");

  std::vector<std::shared_ptr<PluginHostModule>> modules;
  modules.push_back(std::make_shared<MediaLibraryModule>(registry));
  modules.push_back(std::make_shared<LibraryRegistryModule>(registry));
  PluginHost host(options_for(tree, std::move(modules)));
  expect_load_ok(host);

  auto self = registry->library("self");
  ASSERT_NE(self, nullptr) << "插件注册的库未进入注册表";
  auto searcher = self->capability<Searcher>();
  ASSERT_TRUE(searcher.has_value());

  SearchQuery query;
  query.text = "nested";
  CallContext call;
  auto lease = registry->acquire("self", CapabilityId::Search,
                                 musicd::monotonic_ms(), call);
  ASSERT_TRUE(lease.ok()) << lease.error().message;

  std::atomic<bool> finished{false};
  std::string title;
  std::string failure;
  std::thread worker([&] {
    auto result = searcher->get().search(query, call);
    if (!result.ok()) {
      failure = result.error().message;
    } else if (result.value().items.empty()) {
      failure = "返回空页";
    } else {
      title = result.value().items.front().title;
    }
    finished.store(true);
  });

  for (int i = 0; i < 200 && !finished.load(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  if (!finished.load()) {
    worker.detach();
    FAIL() << "库搜索未在 10 秒内完成（疑似自锁）";
    return;
  }
  worker.join();
  EXPECT_TRUE(failure.empty()) << failure;
  EXPECT_EQ(title, "nested:leaf-hit");
  lease.value().finish(std::nullopt);
}

// ---------------------------------------------------------------------------
// D：先匹配已有艺术家/专辑，再复用或新建。

TEST_F(LocalLibraryFixture, PluginReusesMatchedArtistAndAlbum) {
  const Artist existing_artist = make_artist("Existing Artist");
  const Album existing_album = make_album("Existing Album", existing_artist.ref);
  ASSERT_FALSE(existing_artist.ref.entity_id.empty());
  ASSERT_FALSE(existing_album.ref.entity_id.empty());

  auto registry = registry_with_local();

  TempTree tree;
  tree.add_plugin("library_matcher", "library_matcher", R"lua(
  local lib, err = host.library.open("local-main", {"search", "library_write"})
  assert(lib ~= nil, "open local-main 失败: " .. tostring(err and err.message))

  local ares, aerr = lib:search({ text = "Existing Artist", types = {"artist"} }):await()
  assert(ares ~= nil and aerr == nil, "艺术家搜索失败: " .. tostring(aerr and aerr.message))
  assert(#ares.items >= 1, "未匹配到已有艺术家")
  local existing_artist = ares.items[1].ref

  local bres, berr = lib:search({ text = "Existing Album", types = {"album"} }):await()
  assert(bres ~= nil and berr == nil, "专辑搜索失败: " .. tostring(berr and berr.message))
  assert(#bres.items >= 1, "未匹配到已有专辑")
  local existing_album = bres.items[1].ref
  assert(existing_album.entity_type == "album", "专辑命中类型不符")

  local new_albums, nerr = lib:create_albums({
    { title = "Brand New Album", year = 2024, album_artists = { existing_artist } },
  }):await()
  assert(new_albums ~= nil and nerr == nil, "新建专辑失败: " .. tostring(nerr and nerr.message))
  local new_album = new_albums[1].ref
  assert(new_album.entity_type == "album", "新专辑 ref 类型不符")

  local tracks, terr = lib:create_tracks({
    { storage_entity_id = "22222222-2222-4222-8222-222222222222", title = "Into Existing",
      duration_ms = 100000, bitrate = 256, sample_rate = 44100, channels = 2,
      format = "flac", size_bytes = 1000,
      artists = { existing_artist }, album = existing_album },
    { storage_entity_id = "33333333-3333-4333-8333-333333333333", title = "Into New",
      duration_ms = 200000, bitrate = 128, sample_rate = 48000, channels = 2,
      format = "ogg", size_bytes = 2000,
      artists = { existing_artist }, album = new_album },
  }):await()
  assert(tracks ~= nil and terr == nil, "写入曲目失败: " .. tostring(terr and terr.message))
  assert(#tracks == 2, "写入曲目数量不符")
  )lua");

  std::vector<std::shared_ptr<PluginHostModule>> modules;
  modules.push_back(std::make_shared<LibraryRegistryModule>(registry));
  PluginHost host(options_for(tree, std::move(modules)));
  expect_load_ok(host);

  EXPECT_EQ(count_rows("artist"), 1);
  EXPECT_EQ(count_rows("album"), 2);
  EXPECT_EQ(count_rows("track"), 2);

  const auto album_ids = session_->query("SELECT id FROM album ORDER BY id", {});
  ASSERT_EQ(album_ids.rows.size(), 2u);
  const auto tracks = session_->query(
      "SELECT album_id, duration_ms, bitrate, sample_rate, channels, format,"
      " size_bytes FROM track ORDER BY id",
      {});
  ASSERT_EQ(tracks.rows.size(), 2u);
  EXPECT_EQ(std::get<std::int64_t>(tracks.rows[0][0].value),
            std::get<std::int64_t>(album_ids.rows[0][0].value));
  EXPECT_EQ(std::get<std::int64_t>(tracks.rows[1][0].value),
            std::get<std::int64_t>(album_ids.rows[1][0].value));
  EXPECT_EQ(std::get<std::int64_t>(tracks.rows[0][1].value), 100000);
  EXPECT_EQ(std::get<std::int64_t>(tracks.rows[0][2].value), 256);
  EXPECT_EQ(std::get<std::int64_t>(tracks.rows[0][3].value), 44100);
  EXPECT_EQ(std::get<std::string>(tracks.rows[0][5].value), "flac");
  EXPECT_EQ(std::get<std::int64_t>(tracks.rows[1][1].value), 200000);
  EXPECT_EQ(std::get<std::int64_t>(tracks.rows[1][3].value), 48000);
  EXPECT_EQ(std::get<std::string>(tracks.rows[1][5].value), "ogg");
}

} // namespace
