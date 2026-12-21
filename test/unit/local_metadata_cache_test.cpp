// 本地库 -> 领域元数据缓存接线测试。
//
// 只覆盖 fake IMetadataCache 层面的接线：三个 getter 的 ns / 完整 ref / TTL /
// enabled，以及非法 ref 在查缓存前被拒绝。真实 DB 的未命中、命中、过期验证
// 继续由集成测试覆盖，这里不启动 PostgreSQL。

#include <gtest/gtest.h>

#include <chrono>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "cache/metadata_cache.h"
#include "db/session.h"
#include "media/domain.h"
#include "media/source_ref.h"
#include "providers/local/local_library.h"

namespace {

using media_library::Album;
using media_library::AlbumInfo;
using media_library::Artist;
using media_library::ArtistInfo;
using media_library::CallContext;
using media_library::EntityType;
using media_library::Error;
using media_library::ErrorCode;
using media_library::IMetadataCache;
using media_library::LocalLibrary;
using media_library::MetadataCacheConfig;
using media_library::MetadataCacheKey;
using media_library::Playlist;
using media_library::Result;
using media_library::SourceRef;
using media_library::Track;

class RecordingMetadataCache final : public IMetadataCache {
public:
  struct Call {
    std::string kind;
    MetadataCacheKey key;
    MetadataCacheConfig config;
  };

  std::vector<Call> calls;

  Result<std::shared_ptr<const Track>>
  get_track(const MetadataCacheKey &key, const MetadataCacheConfig &config,
            std::function<Result<Track>()>,
            std::function<Result<Track>(musicd::RequestCancel &)>) override {
    calls.push_back(Call{"track", key, config});
    return Result<std::shared_ptr<const Track>>::success(
        std::make_shared<Track>());
  }

  Result<std::shared_ptr<const Album>>
  get_album(const MetadataCacheKey &key, const MetadataCacheConfig &config,
            std::function<Result<Album>()>,
            std::function<Result<Album>(musicd::RequestCancel &)>) override {
    calls.push_back(Call{"album", key, config});
    return Result<std::shared_ptr<const Album>>::success(
        std::make_shared<Album>());
  }

  Result<std::shared_ptr<const Artist>>
  get_artist(const MetadataCacheKey &key, const MetadataCacheConfig &config,
             std::function<Result<Artist>()>,
             std::function<Result<Artist>(musicd::RequestCancel &)>) override {
    calls.push_back(Call{"artist", key, config});
    return Result<std::shared_ptr<const Artist>>::success(
        std::make_shared<Artist>());
  }

  Result<std::shared_ptr<const AlbumInfo>>
  get_album_info(const MetadataCacheKey &, const MetadataCacheConfig &,
                 std::function<Result<AlbumInfo>()>,
                 std::function<Result<AlbumInfo>(musicd::RequestCancel &)>)
      override {
    return unexpected<AlbumInfo>();
  }

  Result<std::shared_ptr<const ArtistInfo>>
  get_artist_info(const MetadataCacheKey &, const MetadataCacheConfig &,
                  std::function<Result<ArtistInfo>()>,
                  std::function<Result<ArtistInfo>(musicd::RequestCancel &)>)
      override {
    return unexpected<ArtistInfo>();
  }

  Result<std::shared_ptr<const Playlist>>
  get_playlist(const MetadataCacheKey &, const MetadataCacheConfig &,
               std::function<Result<Playlist>()>,
               std::function<Result<Playlist>(musicd::RequestCancel &)>)
      override {
    return unexpected<Playlist>();
  }

  Result<std::vector<media_library::TrackBatchItem>>
  get_tracks(const std::vector<MetadataCacheKey> &keys,
             const MetadataCacheConfig &config,
             media_library::BatchFetch batch_fetch,
             media_library::BatchRevalidate batch_revalidate) override {
    std::vector<media_library::TrackBatchItem> out;
    out.reserve(keys.size());
    for (const MetadataCacheKey &key : keys) {
      auto fetch = [batch_fetch, key]() -> Result<Track> {
        if (!batch_fetch) {
          return Result<Track>::failure(Error::make(
              ErrorCode::InvalidRequest, "batch fetch is required"));
        }
        auto fetched = batch_fetch(std::vector<MetadataCacheKey>{key});
        if (!fetched.ok()) {
          return Result<Track>::failure(fetched.error());
        }
        if (fetched.value().size() != 1) {
          return Result<Track>::failure(Error::make(
              ErrorCode::Internal, "batch fetch returned wrong item count"));
        }
        return std::move(fetched.value().front());
      };
      std::function<Result<Track>(musicd::RequestCancel &)> revalidate;
      if (batch_revalidate) {
        revalidate = [batch_revalidate, key](musicd::RequestCancel &cancel) {
          auto refreshed =
              batch_revalidate(std::vector<MetadataCacheKey>{key}, cancel);
          if (!refreshed.ok()) {
            return Result<Track>::failure(refreshed.error());
          }
          if (refreshed.value().size() != 1) {
            return Result<Track>::failure(Error::make(
                ErrorCode::Internal,
                "batch revalidate returned wrong item count"));
          }
          return std::move(refreshed.value().front());
        };
      }
      auto cached =
          get_track(key, config, std::move(fetch), std::move(revalidate));
      if (!cached.ok()) {
        out.push_back(media_library::TrackBatchItem::failure(cached.error()));
      } else if (!cached.value()) {
        out.push_back(media_library::TrackBatchItem::failure(Error::make(
            ErrorCode::Internal, "cache returned null track")));
      } else {
        out.push_back(media_library::TrackBatchItem::success(*cached.value()));
      }
    }
    return Result<std::vector<media_library::TrackBatchItem>>::success(
        std::move(out));
  }

  void invalidate(const MetadataCacheKey &) override {}

private:
  template <typename T>
  static Result<std::shared_ptr<const T>> unexpected() {
    return Result<std::shared_ptr<const T>>::failure(
        Error::make(ErrorCode::InvalidRequest, "unexpected cache entry"));
  }
};

std::shared_ptr<LocalLibrary>
make_library(const std::shared_ptr<IMetadataCache> &cache,
             std::chrono::milliseconds ttl = std::chrono::milliseconds{1500}) {
  return std::make_shared<LocalLibrary>(
      "local-main", "Local",
      []() -> db::Session & { throw std::logic_error("no database"); },
      nullptr, cache, ttl);
}

TEST(LocalMetadataCacheTest, ForwardsKeysAndConfigForThreeGetters) {
  auto cache = std::make_shared<RecordingMetadataCache>();
  auto library = make_library(cache);

  const auto track = library->get_track(
      SourceRef{"local-main", EntityType::Track, "123"}, CallContext{});
  ASSERT_TRUE(track.ok()) << track.error().message;
  const auto album = library->get_album(
      SourceRef{"local-main", EntityType::Album, "456"}, CallContext{});
  ASSERT_TRUE(album.ok()) << album.error().message;
  const auto artist = library->get_artist(
      SourceRef{"local-main", EntityType::Artist, "789"}, CallContext{});
  ASSERT_TRUE(artist.ok()) << artist.error().message;

  ASSERT_EQ(cache->calls.size(), 3u);
  EXPECT_EQ(cache->calls[0].kind, "track");
  EXPECT_EQ(cache->calls[0].key.ns, "track");
  EXPECT_EQ(cache->calls[0].key.id, "local-main:track:123");
  EXPECT_EQ(cache->calls[0].config.ttl, std::chrono::milliseconds{1500});
  EXPECT_TRUE(cache->calls[0].config.enabled);

  EXPECT_EQ(cache->calls[1].kind, "album");
  EXPECT_EQ(cache->calls[1].key.ns, "album");
  EXPECT_EQ(cache->calls[1].key.id, "local-main:album:456");
  EXPECT_EQ(cache->calls[1].config.ttl, std::chrono::milliseconds{1500});
  EXPECT_TRUE(cache->calls[1].config.enabled);

  EXPECT_EQ(cache->calls[2].kind, "artist");
  EXPECT_EQ(cache->calls[2].key.ns, "artist");
  EXPECT_EQ(cache->calls[2].key.id, "local-main:artist:789");
  EXPECT_EQ(cache->calls[2].config.ttl, std::chrono::milliseconds{1500});
  EXPECT_TRUE(cache->calls[2].config.enabled);
}

TEST(LocalMetadataCacheTest, RejectsInvalidRefsBeforeCache) {
  auto cache = std::make_shared<RecordingMetadataCache>();
  auto library = make_library(cache);

  const auto wrong_library = library->get_track(
      SourceRef{"other", EntityType::Track, "1"}, CallContext{});
  ASSERT_FALSE(wrong_library.ok());
  EXPECT_EQ(wrong_library.error().code, ErrorCode::InvalidRequest);

  const auto wrong_type = library->get_track(
      SourceRef{"local-main", EntityType::Album, "1"}, CallContext{});
  ASSERT_FALSE(wrong_type.ok());
  EXPECT_EQ(wrong_type.error().code, ErrorCode::InvalidRequest);

  const auto malformed = library->get_track(
      SourceRef{"local-main", EntityType::Track, "01"}, CallContext{});
  ASSERT_FALSE(malformed.ok());
  EXPECT_EQ(malformed.error().code, ErrorCode::NotFound);

  const auto bad_album = library->get_album(
      SourceRef{"local-main", EntityType::Album, "abc"}, CallContext{});
  ASSERT_FALSE(bad_album.ok());
  EXPECT_EQ(bad_album.error().code, ErrorCode::NotFound);

  const auto bad_artist = library->get_artist(
      SourceRef{"local-main", EntityType::Artist, "0"}, CallContext{});
  ASSERT_FALSE(bad_artist.ok());
  EXPECT_EQ(bad_artist.error().code, ErrorCode::NotFound);

  EXPECT_TRUE(cache->calls.empty());
}

TEST(LocalMetadataCacheTest, BatchGetTracksReturnsEmptyForEmptyInput) {
  auto cache = std::make_shared<RecordingMetadataCache>();
  auto library = make_library(cache);

  const auto result = library->get_tracks({}, CallContext{});
  ASSERT_TRUE(result.ok()) << result.error().message;
  EXPECT_TRUE(result.value().empty());
  EXPECT_TRUE(cache->calls.empty());
}

TEST(LocalMetadataCacheTest, BatchGetTracksKeepsDuplicatesAndCachesEach) {
  auto cache = std::make_shared<RecordingMetadataCache>();
  auto library = make_library(cache);

  const auto result = library->get_tracks(
      {SourceRef{"local-main", EntityType::Track, "123"},
       SourceRef{"local-main", EntityType::Track, "123"}},
      CallContext{});
  ASSERT_TRUE(result.ok()) << result.error().message;
  ASSERT_EQ(result.value().size(), 2u);
  EXPECT_TRUE(result.value()[0].ok());
  EXPECT_TRUE(result.value()[1].ok());
  EXPECT_EQ(cache->calls.size(), 2u);
  EXPECT_EQ(cache->calls[0].key.id, "local-main:track:123");
  EXPECT_EQ(cache->calls[1].key.id, "local-main:track:123");
}

TEST(LocalMetadataCacheTest, BatchGetTracksRejectsForeignRefBeforeCache) {
  auto cache = std::make_shared<RecordingMetadataCache>();
  auto library = make_library(cache);

  const auto result = library->get_tracks(
      {SourceRef{"local-main", EntityType::Track, "1"},
       SourceRef{"other", EntityType::Track, "2"}},
      CallContext{});
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, ErrorCode::InvalidRequest);
  EXPECT_TRUE(cache->calls.empty());
}

TEST(LocalMetadataCacheTest, BatchGetTracksMarksBadInternalIdPerItem) {
  auto cache = std::make_shared<RecordingMetadataCache>();
  auto library = make_library(cache);

  const auto result = library->get_tracks(
      {SourceRef{"local-main", EntityType::Track, "123"},
       SourceRef{"local-main", EntityType::Track, "01"}},
      CallContext{});
  ASSERT_TRUE(result.ok()) << result.error().message;
  ASSERT_EQ(result.value().size(), 2u);
  EXPECT_TRUE(result.value()[0].ok());
  ASSERT_FALSE(result.value()[1].ok());
  EXPECT_EQ(result.value()[1].error().code, ErrorCode::NotFound);
  ASSERT_EQ(cache->calls.size(), 1u);
  EXPECT_EQ(cache->calls[0].key.id, "local-main:track:123");
}

} // namespace