// 插件目录回调冒烟测试。
//
// 使用共享 Lua 插件依次调用五个 catalog_read 回调，验证每个回调内部的
// 两次 HTTP await 以及 C++ ↔ Lua 参数/结果转换。

#include "test_support.h"

#include <gtest/gtest.h>

#include <string>

namespace {

using plugin_catalog_test::CatalogFixture;
using plugin_catalog_test::kHttpBody;
using plugin_catalog_test::kLibraryId;
using plugin_catalog_test::make_context;

using media_library::AlbumRef;
using media_library::ArtistRef;
using media_library::EntityType;
using media_library::PageRequest;
using media_library::TrackRef;

const std::string kHttpPair = std::string(kHttpBody) + "+" + kHttpBody;

TEST(PluginCatalogSmokeTest, AllCallbacksAwaitHttpAndConvertResults) {
  CatalogFixture fixture;
  std::string start_error;
  ASSERT_TRUE(fixture.start(start_error)) << start_error;
  auto &reader = fixture.reader();
  const auto ctx = make_context();

  const TrackRef track1{kLibraryId, EntityType::Track, "t1"};
  const TrackRef track2{kLibraryId, EntityType::Track, "t2"};
  auto tracks = reader.get_tracks({track1, track2}, ctx);
  ASSERT_TRUE(tracks.ok()) << tracks.error().message;
  ASSERT_EQ(tracks.value().size(), 2u);
  ASSERT_TRUE(tracks.value()[0].ok());
  ASSERT_TRUE(tracks.value()[1].ok());
  const auto &first_track = tracks.value()[0].value();
  EXPECT_EQ(first_track.ref, track1);
  EXPECT_EQ(first_track.title, "track:t1:" + kHttpPair);
  EXPECT_EQ(first_track.duration_ms, 4200);
  EXPECT_EQ(first_track.track_no, 1);
  EXPECT_TRUE(first_track.playable);
  ASSERT_EQ(first_track.artists.size(), 1u);
  EXPECT_EQ(first_track.artists[0].name, "Artist t1");
  EXPECT_EQ(first_track.artists[0].ref.entity_type, EntityType::Artist);
  EXPECT_EQ(first_track.artists[0].ref.entity_id, "a-t1");
  ASSERT_TRUE(first_track.album.has_value());
  EXPECT_EQ(first_track.album->title, "Album 1");
  EXPECT_EQ(first_track.album->ref.entity_id, "album-1");
  EXPECT_EQ(tracks.value()[1].value().title, "track:t2:" + kHttpPair);

  const AlbumRef album_ref{kLibraryId, EntityType::Album, "al1"};
  auto album = reader.get_album(album_ref, ctx);
  ASSERT_TRUE(album.ok()) << album.error().message;
  EXPECT_EQ(album.value().ref, album_ref);
  EXPECT_EQ(album.value().title, "album:al1:" + kHttpPair);
  EXPECT_EQ(album.value().year, 2024);
  ASSERT_EQ(album.value().artists.size(), 1u);
  EXPECT_EQ(album.value().artists[0].ref.entity_type,
            EntityType::AlbumArtist);
  EXPECT_EQ(album.value().artists[0].ref.entity_id, "aa-al1");

  const ArtistRef artist_ref{kLibraryId, EntityType::Artist, "ar1"};
  auto artist = reader.get_artist(artist_ref, ctx);
  ASSERT_TRUE(artist.ok()) << artist.error().message;
  EXPECT_EQ(artist.value().ref, artist_ref);
  EXPECT_EQ(artist.value().name, "artist:ar1:" + kHttpPair);
  EXPECT_EQ(artist.value().sort_name, "sorted-ar1");

  PageRequest page;
  page.cursor = "cursor-7";
  page.limit = 17;
  page.offset = 3;
  auto album_tracks = reader.list_album_tracks(album_ref, page, ctx);
  ASSERT_TRUE(album_tracks.ok()) << album_tracks.error().message;
  ASSERT_EQ(album_tracks.value().items.size(), 1u);
  const auto &page_track = album_tracks.value().items[0];
  EXPECT_EQ(page_track.ref.entity_type, EntityType::Track);
  EXPECT_EQ(page_track.ref.entity_id, "track-from-al1");
  EXPECT_EQ(page_track.title,
            "album-tracks:cursor-7:17:3:" + kHttpPair);
  EXPECT_TRUE(page_track.playable);
  EXPECT_EQ(album_tracks.value().next_cursor, "cursor-next");
  EXPECT_TRUE(album_tracks.value().has_more);

  auto artist_albums = reader.list_artist_albums(artist_ref, page, ctx);
  ASSERT_TRUE(artist_albums.ok()) << artist_albums.error().message;
  ASSERT_EQ(artist_albums.value().items.size(), 1u);
  const auto &page_album = artist_albums.value().items[0];
  EXPECT_EQ(page_album.ref.entity_type, EntityType::Album);
  EXPECT_EQ(page_album.ref.entity_id, "album-from-ar1");
  EXPECT_EQ(page_album.title,
            "artist-albums:cursor-7:17:3:" + kHttpPair);
  EXPECT_EQ(artist_albums.value().next_cursor, "albums-next");
  EXPECT_TRUE(artist_albums.value().has_more);

  // 五个回调各发起两次 HTTP 请求。
  EXPECT_EQ(fixture.request_count(), 10u);

  fixture.host().close();
  EXPECT_EQ(fixture.request_count(), 10u);
  EXPECT_EQ(fixture.registry().library(kLibraryId), nullptr);
}

} // namespace
