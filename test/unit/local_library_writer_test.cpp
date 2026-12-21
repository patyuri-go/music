// LocalLibrary 写能力（LibraryWriter）单元测试。
//
// 每个用例使用独立的临时 SQLite 文件，开启外键约束后跑真实 schema，
// 通过 session provider 注入 LocalLibrary；不连主库、不访问网络。

#include <gtest/gtest.h>

#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "cache/metadata_cache.h"
#include "db/db.h"
#include "db/schema.h"
#include "media/domain.h"
#include "media/library.h"
#include "media/source_ref.h"
#include "providers/local/local_library.h"

namespace {

using media_library::Album;
using media_library::AlbumArtistRef;
using media_library::AlbumCreate;
using media_library::AlbumPatch;
using media_library::AlbumRef;
using media_library::AlbumUpdate;
using media_library::Artist;
using media_library::ArtistCreate;
using media_library::ArtistPatch;
using media_library::ArtistRef;
using media_library::ArtistUpdate;
using media_library::CallContext;
using media_library::CapabilityId;
using media_library::EntityType;
using media_library::Error;
using media_library::ErrorCode;
using media_library::IMetadataCache;
using media_library::LibraryWriter;
using media_library::LocalLibrary;
using media_library::MetadataCacheConfig;
using media_library::MetadataCacheKey;
using media_library::Patch;
using media_library::Result;
using media_library::SourceRef;
using media_library::Status;
using media_library::Track;
using media_library::TrackCreate;
using media_library::TrackLyricsUpdate;
using media_library::TrackPatch;
using media_library::TrackRef;
using media_library::TrackUpdate;

constexpr const char *kLibraryId = "local-main";
constexpr const char *kUuidA = "11111111-1111-4111-8111-111111111111";
constexpr const char *kUuidB = "22222222-2222-4222-8222-222222222222";
constexpr const char *kUuidC = "33333333-3333-4333-8333-333333333333";
constexpr const char *kArtwork = "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa";

class RecordingMetadataCache final : public IMetadataCache {
public:
  std::vector<MetadataCacheKey> invalidations;

  Result<std::shared_ptr<const Track>>
  get_track(const MetadataCacheKey &, const MetadataCacheConfig &,
            std::function<Result<Track>()>,
            std::function<Result<Track>(musicd::RequestCancel &)>) override {
    return fail<Track>();
  }

  Result<std::vector<media_library::TrackBatchItem>>
  get_tracks(const std::vector<MetadataCacheKey> &,
             const MetadataCacheConfig &, media_library::BatchFetch,
             media_library::BatchRevalidate) override {
    return Result<std::vector<media_library::TrackBatchItem>>::failure(
        Error::make(ErrorCode::Internal, "unexpected cache call"));
  }

  Result<std::shared_ptr<const Album>>
  get_album(const MetadataCacheKey &, const MetadataCacheConfig &,
            std::function<Result<Album>()>,
            std::function<Result<Album>(musicd::RequestCancel &)>) override {
    return fail<Album>();
  }

  Result<std::shared_ptr<const Artist>>
  get_artist(const MetadataCacheKey &, const MetadataCacheConfig &,
             std::function<Result<Artist>()>,
             std::function<Result<Artist>(musicd::RequestCancel &)>) override {
    return fail<Artist>();
  }

  Result<std::shared_ptr<const media_library::AlbumInfo>>
  get_album_info(const MetadataCacheKey &, const MetadataCacheConfig &,
                 std::function<Result<media_library::AlbumInfo>()>,
                 std::function<Result<media_library::AlbumInfo>(
                     musicd::RequestCancel &)>) override {
    return fail<media_library::AlbumInfo>();
  }

  Result<std::shared_ptr<const media_library::ArtistInfo>>
  get_artist_info(const MetadataCacheKey &, const MetadataCacheConfig &,
                  std::function<Result<media_library::ArtistInfo>()>,
                  std::function<Result<media_library::ArtistInfo>(
                      musicd::RequestCancel &)>) override {
    return fail<media_library::ArtistInfo>();
  }

  Result<std::shared_ptr<const media_library::Playlist>>
  get_playlist(const MetadataCacheKey &, const MetadataCacheConfig &,
               std::function<Result<media_library::Playlist>()>,
               std::function<Result<media_library::Playlist>(
                   musicd::RequestCancel &)>) override {
    return fail<media_library::Playlist>();
  }

  void invalidate(const MetadataCacheKey &key) override {
    invalidations.push_back(key);
  }

private:
  template <typename T>
  static Result<std::shared_ptr<const T>> fail() {
    return Result<std::shared_ptr<const T>>::failure(
        Error::make(ErrorCode::Internal, "unexpected cache call"));
  }
};

class LocalLibraryWriterTest : public ::testing::Test {
protected:
  void SetUp() override {
    static int counter = 0;
    dir_ = std::filesystem::temp_directory_path() /
           ("musicd_writer_test_" + std::to_string(::getpid()) + "_" +
            std::to_string(++counter));
    std::filesystem::remove_all(dir_);
    std::filesystem::create_directories(dir_);
    db_path_ = (dir_ / "library.db").string();
    session_ = db::openSqliteSession(db_path_);
    ASSERT_NE(session_, nullptr);
    session_->exec("PRAGMA foreign_keys=ON");
    schema::migrate(*session_);
    cache_ = std::make_shared<RecordingMetadataCache>();
    library_ = std::make_shared<LocalLibrary>(
        kLibraryId, "Local",
        [this]() -> db::Session & { return *session_; }, nullptr, cache_,
        std::chrono::milliseconds{600000});
    library_->initialize();
  }

  void TearDown() override {
    library_.reset();
    cache_.reset();
    session_.reset();
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  static CallContext ctx() { return CallContext{}; }

  SourceRef ref(EntityType type, int id) { return library_->ref_for(type, id); }

  int count_rows(const std::string &table) {
    const auto result =
        session_->query("SELECT COUNT(*) FROM " + table, {});
    return static_cast<int>(
        std::get<std::int64_t>(result.rows.front().front().value));
  }

  Artist make_artist(const std::string &name) {
    auto result =
        library_->create_artists({ArtistCreate{name, std::nullopt}}, ctx());
    EXPECT_TRUE(result.ok()) << result.error().message;
    return result.ok() ? result.value().front() : Artist{};
  }

  Album make_album(const std::string &title,
                   const std::vector<ArtistRef> &artists,
                   std::optional<std::string> artwork = std::nullopt,
                   std::optional<int> year = std::nullopt) {
    std::vector<AlbumArtistRef> album_artists;
    for (const ArtistRef &artist : artists) {
      album_artists.push_back(media_library::as_album_artist_ref(artist));
    }
    auto result = library_->create_albums(
        {AlbumCreate{title, year, album_artists, artwork}}, ctx());
    EXPECT_TRUE(result.ok()) << result.error().message;
    return result.ok() ? result.value().front() : Album{};
  }

  Track make_track(const std::string &uuid, const std::string &title,
                   const std::vector<ArtistRef> &artists = {},
                   std::optional<AlbumRef> album = std::nullopt,
                   std::optional<int> track_no = std::nullopt,
                   std::optional<int> disc_no = std::nullopt) {
    auto result = library_->create_tracks(
        {TrackCreate{uuid, title, track_no, disc_no, artists, album}}, ctx());
    EXPECT_TRUE(result.ok()) << result.error().message;
    return result.ok() ? result.value().front() : Track{};
  }

  void expect_invalidated(const char *ns, const SourceRef &r) {
    const std::string id = media_library::to_string(r);
    for (const MetadataCacheKey &key : cache_->invalidations) {
      if (key.ns == ns && key.id == id) {
        return;
      }
    }
    ADD_FAILURE() << "missing invalidation " << ns << "/" << id;
  }

  std::filesystem::path dir_;
  std::string db_path_;
  std::unique_ptr<db::Session> session_;
  std::shared_ptr<RecordingMetadataCache> cache_;
  std::shared_ptr<LocalLibrary> library_;
};

TEST(LocalLibraryWriterConstructionTest, RequiresSessionProvider) {
  EXPECT_THROW(
      LocalLibrary(kLibraryId, "Local", LocalLibrary::SessionProvider{}),
      std::invalid_argument);
}

TEST_F(LocalLibraryWriterTest, RegistersCapabilityAndReportsSupport) {
  EXPECT_TRUE(library_->capabilities().supports(CapabilityId::LibraryWrite));
  EXPECT_TRUE(library_->capabilities().available(CapabilityId::LibraryWrite));
  auto writer = library_->capability<LibraryWriter>();
  ASSERT_TRUE(writer.has_value());
  EXPECT_EQ(&writer->get(), static_cast<LibraryWriter *>(library_.get()));
}

TEST_F(LocalLibraryWriterTest, CreateArtistsAlbumsTracksPreservesOrder) {
  auto artists = library_->create_artists(
      {ArtistCreate{"Beta", "beta, the"}, ArtistCreate{"Alpha", std::nullopt}},
      ctx());
  ASSERT_TRUE(artists.ok()) << artists.error().message;
  ASSERT_EQ(artists.value().size(), 2u);
  EXPECT_EQ(artists.value()[0].name, "Beta");
  EXPECT_EQ(artists.value()[0].sort_name, "beta, the");
  EXPECT_EQ(artists.value()[1].name, "Alpha");
  EXPECT_EQ(artists.value()[1].sort_name, "");

  auto empty = library_->create_artists({}, ctx());
  ASSERT_TRUE(empty.ok());
  EXPECT_TRUE(empty.value().empty());

  const ArtistRef beta = artists.value()[0].ref;
  const ArtistRef alpha = artists.value()[1].ref;
  auto album = library_->create_albums(
      {AlbumCreate{"Record", 1999,
                   {media_library::as_album_artist_ref(alpha),
                    media_library::as_album_artist_ref(beta)},
                   std::string(kArtwork)}},
      ctx());
  ASSERT_TRUE(album.ok()) << album.error().message;
  ASSERT_EQ(album.value().size(), 1u);
  const Album &album_snapshot = album.value()[0];
  EXPECT_EQ(album_snapshot.title, "Record");
  EXPECT_EQ(album_snapshot.year, 1999);
  ASSERT_EQ(album_snapshot.artists.size(), 2u);
  EXPECT_EQ(album_snapshot.artists[0].ref.entity_id, alpha.entity_id);
  EXPECT_EQ(album_snapshot.artists[1].ref.entity_id, beta.entity_id);
  ASSERT_TRUE(album_snapshot.artwork.has_value());

  auto tracks = library_->create_tracks(
      {TrackCreate{kUuidA, "First", 3, 2, {beta, alpha}, album_snapshot.ref},
       TrackCreate{kUuidB, "Second", std::nullopt, std::nullopt, {}, {}}},
      ctx());
  ASSERT_TRUE(tracks.ok()) << tracks.error().message;
  ASSERT_EQ(tracks.value().size(), 2u);
  const Track &first = tracks.value()[0];
  EXPECT_EQ(first.title, "First");
  EXPECT_EQ(first.track_no, 3);
  EXPECT_EQ(first.disc_no, 2);
  ASSERT_EQ(first.artists.size(), 2u);
  EXPECT_EQ(first.artists[0].ref.entity_id, beta.entity_id);
  EXPECT_EQ(first.artists[1].ref.entity_id, alpha.entity_id);
  ASSERT_TRUE(first.album.has_value());
  EXPECT_EQ(first.album->ref.entity_id, album_snapshot.ref.entity_id);
  EXPECT_EQ(first.year, 1999);
  EXPECT_FALSE(first.lyrics_available);
  ASSERT_TRUE(first.artwork.has_value());

  const Track &second = tracks.value()[1];
  EXPECT_EQ(second.title, "Second");
  // 现有领域读取把 SQL NULL 的 track_no 读成 0，disc_no 缺省为 1。
  EXPECT_EQ(second.track_no, 0);
  EXPECT_EQ(second.disc_no, 1);
  EXPECT_TRUE(second.artists.empty());
  EXPECT_FALSE(second.album.has_value());

  // 隐藏合成 root 与合成 path。
  const auto root = session_->query(
      "SELECT name, type FROM scan_root WHERE path = ?",
      {std::string("https://musicd.invalid/local-library-writer")});
  ASSERT_EQ(root.rows.size(), 1u);
  EXPECT_EQ(std::get<std::string>(root.rows[0][0].value),
            "__local_library_writer__");
  EXPECT_EQ(std::get<std::string>(root.rows[0][1].value), "library_writer");
  EXPECT_EQ(count_rows("scan_root"), 1);

  const auto paths =
      session_->query("SELECT path FROM track ORDER BY id", {});
  ASSERT_EQ(paths.rows.size(), 2u);
  EXPECT_EQ(std::get<std::string>(paths.rows[0][0].value),
            std::string("__local_library_writer__/") + kUuidA);
  EXPECT_EQ(std::get<std::string>(paths.rows[1][0].value),
            std::string("__local_library_writer__/") + kUuidB);

  // 再次创建复用同一隐藏 root。
  make_track(kUuidC, "Third");
  EXPECT_EQ(count_rows("scan_root"), 1);
}

TEST_F(LocalLibraryWriterTest, UpdateTracksAlbumsArtists) {
  const Artist a = make_artist("A");
  const Artist b = make_artist("B");
  const Album album = make_album("Old Album", {a.ref}, std::string(kArtwork),
                                2001);
  const Track track =
      make_track(kUuidA, "Old Title", {a.ref}, album.ref, 4, 1);

  TrackPatch patch;
  patch.title = Patch<std::string>::set("New Title");
  patch.track_no = Patch<int>::clear();
  patch.disc_no = Patch<int>::clear();
  patch.artists = Patch<std::vector<ArtistRef>>::set({b.ref, a.ref});
  patch.album = Patch<AlbumRef>::clear();
  auto updated = library_->update_tracks(
      {TrackUpdate{track.ref, patch}}, ctx());
  ASSERT_TRUE(updated.ok()) << updated.error().message;
  ASSERT_EQ(updated.value().size(), 1u);
  const Track &t = updated.value()[0];
  EXPECT_EQ(t.title, "New Title");
  EXPECT_EQ(t.track_no, 0);
  EXPECT_EQ(t.disc_no, 1);
  ASSERT_EQ(t.artists.size(), 2u);
  EXPECT_EQ(t.artists[0].ref.entity_id, b.ref.entity_id);
  EXPECT_EQ(t.artists[1].ref.entity_id, a.ref.entity_id);
  EXPECT_FALSE(t.album.has_value());

  AlbumPatch album_patch;
  album_patch.title = Patch<std::string>::set("New Album");
  album_patch.year = Patch<int>::clear();
  album_patch.album_artists =
      Patch<std::vector<AlbumArtistRef>>::set(
          {media_library::as_album_artist_ref(b.ref)});
  album_patch.artwork_storage_entity_id = Patch<std::string>::clear();
  auto albums = library_->update_albums(
      {AlbumUpdate{album.ref, album_patch}}, ctx());
  ASSERT_TRUE(albums.ok()) << albums.error().message;
  ASSERT_EQ(albums.value().size(), 1u);
  const Album &updated_album = albums.value()[0];
  EXPECT_EQ(updated_album.title, "New Album");
  EXPECT_EQ(updated_album.year, 0);
  ASSERT_EQ(updated_album.artists.size(), 1u);
  EXPECT_EQ(updated_album.artists[0].ref.entity_id, b.ref.entity_id);
  EXPECT_FALSE(updated_album.artwork.has_value());

  // 更新艺术家名会重算关联专辑的 artist_key。
  ArtistPatch artist_patch;
  artist_patch.name = Patch<std::string>::set("B2");
  artist_patch.sort_name = Patch<std::string>::clear();
  auto artists = library_->update_artists(
      {ArtistUpdate{b.ref, artist_patch}}, ctx());
  ASSERT_TRUE(artists.ok()) << artists.error().message;
  ASSERT_EQ(artists.value().size(), 1u);
  EXPECT_EQ(artists.value()[0].name, "B2");
  EXPECT_EQ(artists.value()[0].sort_name, "");
  const auto key_row = session_->query(
      "SELECT artist_key FROM album WHERE id = ?",
      {static_cast<std::int64_t>(
          library_->internal_id_of(album.ref).value())});
  ASSERT_EQ(key_row.rows.size(), 1u);
  EXPECT_EQ(std::get<std::string>(key_row.rows[0][0].value), "b2");
}

TEST_F(LocalLibraryWriterTest, DeleteTracksAlbumsArtistsAndForeignKeyCascade) {
  const Artist artist = make_artist("A");
  const Album album = make_album("Album", {artist.ref});
  const Track track = make_track(kUuidA, "Track", {artist.ref}, album.ref);
  auto lyrics = library_->set_track_lyrics(
      {TrackLyricsUpdate{track.ref, std::string("[00:01.00]hi")}}, ctx());
  ASSERT_TRUE(lyrics.ok()) << lyrics.error().message;
  ASSERT_EQ(count_rows("track_artist"), 1);
  ASSERT_EQ(count_rows("track_lyrics"), 1);
  ASSERT_EQ(count_rows("album_artist"), 1);

  auto album_delete = library_->delete_albums({album.ref}, ctx());
  EXPECT_FALSE(album_delete.ok());
  EXPECT_EQ(album_delete.error().code, ErrorCode::Conflict);

  auto artist_delete = library_->delete_artists({artist.ref}, ctx());
  EXPECT_FALSE(artist_delete.ok());
  EXPECT_EQ(artist_delete.error().code, ErrorCode::Conflict);

  auto track_delete = library_->delete_tracks({track.ref}, ctx());
  ASSERT_TRUE(track_delete.ok()) << track_delete.error().message;
  EXPECT_EQ(count_rows("track"), 0);
  EXPECT_EQ(count_rows("track_artist"), 0);
  EXPECT_EQ(count_rows("track_lyrics"), 0);

  ASSERT_TRUE(library_->delete_albums({album.ref}, ctx()).ok());
  EXPECT_EQ(count_rows("album"), 0);
  EXPECT_EQ(count_rows("album_artist"), 0);

  ASSERT_TRUE(library_->delete_artists({artist.ref}, ctx()).ok());
  EXPECT_EQ(count_rows("artist"), 0);

  // 空批次合法。
  EXPECT_TRUE(library_->delete_tracks({}, ctx()).ok());
  EXPECT_TRUE(library_->delete_albums({}, ctx()).ok());
  EXPECT_TRUE(library_->delete_artists({}, ctx()).ok());
}

TEST_F(LocalLibraryWriterTest, SetTrackLyricsSetSyncAndClear) {
  const Track first = make_track(kUuidA, "First");
  const Track second = make_track(kUuidB, "Second");

  auto set = library_->set_track_lyrics(
      {TrackLyricsUpdate{second.ref, std::string("[00:01.00]line")},
       TrackLyricsUpdate{first.ref, std::string("plain lyrics")}},
      ctx());
  ASSERT_TRUE(set.ok()) << set.error().message;
  ASSERT_EQ(set.value().size(), 2u);
  EXPECT_EQ(set.value()[0].ref.entity_id, second.ref.entity_id);
  EXPECT_EQ(set.value()[1].ref.entity_id, first.ref.entity_id);
  EXPECT_TRUE(set.value()[0].lyrics_available);
  EXPECT_TRUE(set.value()[1].lyrics_available);

  const auto rows = session_->query(
      "SELECT track_id, text, synced FROM track_lyrics ORDER BY track_id", {});
  ASSERT_EQ(rows.rows.size(), 2u);
  EXPECT_EQ(std::get<std::int64_t>(rows.rows[0][2].value), 0);
  EXPECT_EQ(std::get<std::int64_t>(rows.rows[1][2].value), 1);

  auto cleared = library_->set_track_lyrics(
      {TrackLyricsUpdate{first.ref, std::string()},
       TrackLyricsUpdate{second.ref, std::nullopt}},
      ctx());
  ASSERT_TRUE(cleared.ok()) << cleared.error().message;
  EXPECT_FALSE(cleared.value()[0].lyrics_available);
  EXPECT_FALSE(cleared.value()[1].lyrics_available);
  EXPECT_EQ(count_rows("track_lyrics"), 0);
}

TEST_F(LocalLibraryWriterTest, AllOrNothingRollbackOnConflict) {
  const Artist existing = make_artist("Existing");
  const Album existing_album = make_album("Same", {existing.ref});

  // 同批艺术家与已有重名：整批回滚。
  auto artists = library_->create_artists(
      {ArtistCreate{"Fresh", std::nullopt},
       ArtistCreate{"Existing", std::nullopt}},
      ctx());
  ASSERT_FALSE(artists.ok());
  EXPECT_EQ(artists.error().code, ErrorCode::Conflict);
  EXPECT_EQ(count_rows("artist"), 1);

  // 同批内重名也冲突。
  auto same_batch = library_->create_artists(
      {ArtistCreate{"Dup", std::nullopt},
       ArtistCreate{"Dup", std::nullopt}},
      ctx());
  ASSERT_FALSE(same_batch.ok());
  EXPECT_EQ(same_batch.error().code, ErrorCode::Conflict);
  EXPECT_EQ(count_rows("artist"), 1);

  // 同批专辑重名：整批回滚。
  auto albums = library_->create_albums(
      {AlbumCreate{"New Album", std::nullopt,
                   {media_library::as_album_artist_ref(existing.ref)},
                   std::nullopt},
       AlbumCreate{"Same", std::nullopt,
                   {media_library::as_album_artist_ref(existing.ref)},
                   std::nullopt}},
      ctx());
  ASSERT_FALSE(albums.ok());
  EXPECT_EQ(albums.error().code, ErrorCode::Conflict);
  EXPECT_EQ(count_rows("album"), 1);
  EXPECT_EQ(existing_album.title, "Same");

  // 同批曲目第二个 storage UUID 重复：第一个也回滚，隐藏 root 不留下。
  auto tracks = library_->create_tracks(
      {TrackCreate{kUuidA, "One", std::nullopt, std::nullopt, {}, {}},
       TrackCreate{kUuidA, "Two", std::nullopt, std::nullopt, {}, {}}},
      ctx());
  ASSERT_FALSE(tracks.ok());
  EXPECT_EQ(tracks.error().code, ErrorCode::Conflict);
  EXPECT_EQ(count_rows("track"), 0);
  EXPECT_EQ(count_rows("scan_root"), 0);

  // 已存在 storage UUID 冲突：整批回滚。
  const Track track =
      make_track(kUuidA, "Existing Track", {}, {}, std::nullopt, std::nullopt);
  auto dup_uuid = library_->create_tracks(
      {TrackCreate{kUuidB, "Fresh Track", std::nullopt, std::nullopt, {}, {}},
       TrackCreate{kUuidA, "Dup Track", std::nullopt, std::nullopt, {}, {}}},
      ctx());
  ASSERT_FALSE(dup_uuid.ok());
  EXPECT_EQ(dup_uuid.error().code, ErrorCode::Conflict);
  EXPECT_EQ(count_rows("track"), 1);
  EXPECT_EQ(track.title, "Existing Track");

  // 更新批次第二个引用不存在：第一个更新回滚。
  TrackPatch patch;
  patch.title = Patch<std::string>::set("Should Roll Back");
  const SourceRef missing{"local-main", EntityType::Track, "9999"};
  auto update = library_->update_tracks(
      {TrackUpdate{track.ref, patch}, TrackUpdate{missing, TrackPatch{}}},
      ctx());
  ASSERT_FALSE(update.ok());
  EXPECT_EQ(update.error().code, ErrorCode::NotFound);
  const auto title =
      session_->query("SELECT title FROM track WHERE id = ?",
                      {static_cast<std::int64_t>(
                          library_->internal_id_of(track.ref).value())});
  EXPECT_EQ(std::get<std::string>(title.rows[0][0].value), "Existing Track");

  // 艺术家改名导致专辑 artist_key 冲突：整批回滚。
  const Artist other = make_artist("Other");
  make_album("Clash", {existing.ref});
  make_album("Clash", {other.ref});
  ArtistPatch rename;
  rename.name = Patch<std::string>::set("Other");
  auto rename_result = library_->update_artists(
      {ArtistUpdate{existing.ref, rename}}, ctx());
  ASSERT_FALSE(rename_result.ok());
  EXPECT_EQ(rename_result.error().code, ErrorCode::Conflict);
  const auto name =
      session_->query("SELECT name FROM artist WHERE id = ?",
                      {static_cast<std::int64_t>(
                          library_->internal_id_of(existing.ref).value())});
  EXPECT_EQ(std::get<std::string>(name.rows[0][0].value), "Existing");
}

TEST_F(LocalLibraryWriterTest, RejectsInvalidRequestsAndMissingReferences) {
  const Artist artist = make_artist("A");
  const Track track = make_track(kUuidA, "Track", {artist.ref});

  // 错误库、错误类型、非规范 id。
  TrackPatch patch;
  patch.title = Patch<std::string>::set("X");
  auto wrong_library = library_->update_tracks(
      {TrackUpdate{SourceRef{"other", EntityType::Track,
                             track.ref.entity_id},
                   patch}},
      ctx());
  ASSERT_FALSE(wrong_library.ok());
  EXPECT_EQ(wrong_library.error().code, ErrorCode::InvalidRequest);

  auto wrong_type = library_->update_tracks(
      {TrackUpdate{SourceRef{kLibraryId, EntityType::Album,
                             track.ref.entity_id},
                   patch}},
      ctx());
  ASSERT_FALSE(wrong_type.ok());
  EXPECT_EQ(wrong_type.error().code, ErrorCode::InvalidRequest);

  auto bad_id = library_->update_tracks(
      {TrackUpdate{SourceRef{kLibraryId, EntityType::Track, "01"}, patch}},
      ctx());
  ASSERT_FALSE(bad_id.ok());
  EXPECT_EQ(bad_id.error().code, ErrorCode::InvalidRequest);

  auto duplicate_update = library_->update_tracks(
      {TrackUpdate{track.ref, patch}, TrackUpdate{track.ref, patch}}, ctx());
  ASSERT_FALSE(duplicate_update.ok());
  EXPECT_EQ(duplicate_update.error().code, ErrorCode::InvalidRequest);

  TrackPatch clear_title;
  clear_title.title = Patch<std::string>::clear();
  auto clear_result = library_->update_tracks(
      {TrackUpdate{track.ref, clear_title}}, ctx());
  ASSERT_FALSE(clear_result.ok());
  EXPECT_EQ(clear_result.error().code, ErrorCode::InvalidRequest);

  TrackPatch empty_title;
  empty_title.title = Patch<std::string>::set("   ");
  auto empty_result = library_->update_tracks(
      {TrackUpdate{track.ref, empty_title}}, ctx());
  ASSERT_FALSE(empty_result.ok());
  EXPECT_EQ(empty_result.error().code, ErrorCode::InvalidRequest);

  TrackPatch negative_track_no;
  negative_track_no.track_no = Patch<int>::set(-1);
  auto negative_result = library_->update_tracks(
      {TrackUpdate{track.ref, negative_track_no}}, ctx());
  ASSERT_FALSE(negative_result.ok());
  EXPECT_EQ(negative_result.error().code, ErrorCode::InvalidRequest);

  TrackPatch bad_disc;
  bad_disc.disc_no = Patch<int>::set(0);
  auto bad_disc_result = library_->update_tracks(
      {TrackUpdate{track.ref, bad_disc}}, ctx());
  ASSERT_FALSE(bad_disc_result.ok());
  EXPECT_EQ(bad_disc_result.error().code, ErrorCode::InvalidRequest);

  auto bad_uuid = library_->create_tracks(
      {TrackCreate{"not-a-uuid", "Bad", std::nullopt, std::nullopt, {}, {}}},
      ctx());
  ASSERT_FALSE(bad_uuid.ok());
  EXPECT_EQ(bad_uuid.error().code, ErrorCode::InvalidRequest);

  auto duplicate_artist = library_->create_tracks(
      {TrackCreate{kUuidB, "Dup Artist", std::nullopt, std::nullopt,
                   {artist.ref, artist.ref}, {}}},
      ctx());
  ASSERT_FALSE(duplicate_artist.ok());
  EXPECT_EQ(duplicate_artist.error().code, ErrorCode::InvalidRequest);

  // AlbumArtistRef 类型不匹配。
  AlbumCreate bad_artist_type{
      "Bad Type", std::nullopt, {artist.ref}, std::nullopt};
  auto bad_album = library_->create_albums({bad_artist_type}, ctx());
  ASSERT_FALSE(bad_album.ok());
  EXPECT_EQ(bad_album.error().code, ErrorCode::InvalidRequest);

  AlbumPatch clear_album_title;
  clear_album_title.title = Patch<std::string>::clear();
  auto clear_album = library_->update_albums(
      {AlbumUpdate{ref(EntityType::Album, 1), clear_album_title}}, ctx());
  ASSERT_FALSE(clear_album.ok());
  EXPECT_EQ(clear_album.error().code, ErrorCode::InvalidRequest);

  ArtistPatch clear_artist_name;
  clear_artist_name.name = Patch<std::string>::clear();
  auto clear_artist = library_->update_artists(
      {ArtistUpdate{artist.ref, clear_artist_name}}, ctx());
  ASSERT_FALSE(clear_artist.ok());
  EXPECT_EQ(clear_artist.error().code, ErrorCode::InvalidRequest);

  // 引用不存在的实体返回 NotFound。
  const TrackRef missing_track{"local-main", EntityType::Track, "999"};
  auto missing = library_->delete_tracks({missing_track}, ctx());
  ASSERT_FALSE(missing.ok());
  EXPECT_EQ(missing.error().code, ErrorCode::NotFound);

  auto missing_album = library_->create_albums(
      {AlbumCreate{"Missing Artist", std::nullopt,
                   {media_library::as_album_artist_ref(
                       SourceRef{kLibraryId, EntityType::Artist, "999"})},
                   std::nullopt}},
      ctx());
  ASSERT_FALSE(missing_album.ok());
  EXPECT_EQ(missing_album.error().code, ErrorCode::NotFound);

  auto missing_artist = library_->create_tracks(
      {TrackCreate{kUuidB, "Missing Artist", std::nullopt, std::nullopt,
                   {SourceRef{kLibraryId, EntityType::Artist, "999"}}, {}}},
      ctx());
  ASSERT_FALSE(missing_artist.ok());
  EXPECT_EQ(missing_artist.error().code, ErrorCode::NotFound);
}

TEST_F(LocalLibraryWriterTest, InvalidatesCacheAfterCommitOnly) {
  const Artist a = make_artist("A");
  const Artist b = make_artist("B");
  const Album album = make_album("Album", {a.ref});
  const Track track = make_track(kUuidA, "Track", {a.ref}, album.ref);
  cache_->invalidations.clear();

  TrackPatch patch;
  patch.title = Patch<std::string>::set("Updated");
  ASSERT_TRUE(library_->update_tracks({TrackUpdate{track.ref, patch}}, ctx())
                  .ok());
  expect_invalidated("track", track.ref);
  ASSERT_EQ(cache_->invalidations.size(), 1u);

  // 失败批次不得失效缓存。
  cache_->invalidations.clear();
  const SourceRef missing{"local-main", EntityType::Track, "999"};
  ASSERT_FALSE(library_->update_tracks(
                   {TrackUpdate{track.ref, patch}, TrackUpdate{missing, patch}},
                   ctx())
                   .ok());
  EXPECT_TRUE(cache_->invalidations.empty());

  cache_->invalidations.clear();
  AlbumPatch album_patch;
  album_patch.album_artists = Patch<std::vector<AlbumArtistRef>>::set(
      {media_library::as_album_artist_ref(b.ref)});
  ASSERT_TRUE(library_->update_albums({AlbumUpdate{album.ref, album_patch}},
                                      ctx())
                  .ok());
  expect_invalidated("album", album.ref);
  expect_invalidated("track", track.ref);
  expect_invalidated("artist", b.ref);

  cache_->invalidations.clear();
  ArtistPatch artist_patch;
  artist_patch.name = Patch<std::string>::set("A2");
  ASSERT_TRUE(library_->update_artists(
                  {ArtistUpdate{a.ref, artist_patch}}, ctx())
                  .ok());
  expect_invalidated("artist", a.ref);
  expect_invalidated("track", track.ref);

  cache_->invalidations.clear();
  ASSERT_TRUE(library_->set_track_lyrics(
                  {TrackLyricsUpdate{track.ref, std::string("lyrics")}}, ctx())
                  .ok());
  expect_invalidated("track", track.ref);

  cache_->invalidations.clear();
  ASSERT_TRUE(library_->delete_tracks({track.ref}, ctx()).ok());
  expect_invalidated("track", track.ref);
  ASSERT_EQ(cache_->invalidations.size(), 1u);

  cache_->invalidations.clear();
  ASSERT_TRUE(library_->delete_albums({album.ref}, ctx()).ok());
  expect_invalidated("album", album.ref);
}

TEST_F(LocalLibraryWriterTest, EntityLinkMemberBlocksDelete) {
  const Artist artist = make_artist("A");
  const Album album = make_album("Album", {artist.ref});
  const Track track = make_track(kUuidA, "Track", {artist.ref}, album.ref);

  session_->execute("INSERT INTO entity_link(entity_type) VALUES (?)",
                    {std::string("track")});
  const auto track_link = session_->lastInsertId();
  session_->execute(
      "INSERT INTO entity_link_member(link_id, library_id, entity_type, "
      "entity_id) VALUES (?, ?, ?, ?)",
      {track_link, std::string(kLibraryId), std::string("track"),
       track.ref.entity_id});
  auto blocked = library_->delete_tracks({track.ref}, ctx());
  ASSERT_FALSE(blocked.ok());
  EXPECT_EQ(blocked.error().code, ErrorCode::Conflict);
  EXPECT_EQ(count_rows("track"), 1);

  session_->execute("INSERT INTO entity_link(entity_type) VALUES (?)",
                    {std::string("album")});
  const auto album_link = session_->lastInsertId();
  session_->execute(
      "INSERT INTO entity_link_member(link_id, library_id, entity_type, "
      "entity_id) VALUES (?, ?, ?, ?)",
      {album_link, std::string(kLibraryId), std::string("album"),
       album.ref.entity_id});
  auto album_blocked = library_->delete_albums({album.ref}, ctx());
  ASSERT_FALSE(album_blocked.ok());
  EXPECT_EQ(album_blocked.error().code, ErrorCode::Conflict);

  // 解除 track/album 的 entity link 后再验证 artist 的 entity link 阻止删除。
  session_->execute(
      "DELETE FROM entity_link_member WHERE library_id = ? AND "
      "entity_type = 'track' AND entity_id = ?",
      {std::string(kLibraryId), track.ref.entity_id});
  ASSERT_TRUE(library_->delete_tracks({track.ref}, ctx()).ok());
  session_->execute(
      "DELETE FROM entity_link_member WHERE library_id = ? AND "
      "entity_type = 'album' AND entity_id = ?",
      {std::string(kLibraryId), album.ref.entity_id});
  ASSERT_TRUE(library_->delete_albums({album.ref}, ctx()).ok());

  session_->execute("INSERT INTO entity_link(entity_type) VALUES (?)",
                    {std::string("artist")});
  const auto artist_link = session_->lastInsertId();
  session_->execute(
      "INSERT INTO entity_link_member(link_id, library_id, entity_type, "
      "entity_id) VALUES (?, ?, ?, ?)",
      {artist_link, std::string(kLibraryId), std::string("artist"),
       artist.ref.entity_id});
  auto artist_blocked = library_->delete_artists({artist.ref}, ctx());
  ASSERT_FALSE(artist_blocked.ok());
  EXPECT_EQ(artist_blocked.error().code, ErrorCode::Conflict);
  EXPECT_EQ(count_rows("artist"), 1);
}

} // namespace
