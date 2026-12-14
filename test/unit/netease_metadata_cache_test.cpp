// 网易云库 -> 领域元数据缓存接线测试。
//
// 三层覆盖：
//   1. Fake IMetadataCache：六个入口的 namespace / key / TTL / enabled；
//      fetch/revalidate 闭包；无缓存时直接访问上游。
//   2. 真实内存缓存 + 手动任务池：未命中、命中、过期返回旧值并排队验证、
//      验证成功后换成新值；ttl=0 完全绕过缓存。
//   3. 独立 NeteaseClient：客户端 JSON 缓存关闭后，连续两次请求都会到 transport。

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "cache/metadata_cache.h"
#include "core/task_pool.h"
#include "media/domain.h"
#include "media/source_ref.h"
#include "providers/netease/api/client.h"
#include "providers/netease/api/transport.h"
#include "providers/netease/netease_library.h"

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
using media_library::MetadataCacheConfig;
using media_library::MetadataCacheKey;
using media_library::MetadataCacheOptions;
using media_library::NeteaseLibrary;
using media_library::Playlist;
using media_library::Result;
using media_library::SourceRef;
using media_library::Track;
using musicd::RequestCancel;

constexpr const char *kSongOne = R"json({
  "code": 200,
  "songs": [{
    "id": 101,
    "name": "one",
    "dt": 1000,
    "fee": 0,
    "no": 1,
    "ar": [],
    "al": {"id": 0, "name": ""}
  }]
})json";

constexpr const char *kSongNew = R"json({
  "code": 200,
  "songs": [{
    "id": 101,
    "name": "new",
    "dt": 1000,
    "fee": 0,
    "no": 1,
    "ar": [],
    "al": {"id": 0, "name": ""}
  }]
})json";

SourceRef make_ref(EntityType type, std::string id) {
  SourceRef ref;
  ref.library_id = "netease-main";
  ref.entity_type = type;
  ref.entity_id = std::move(id);
  return ref;
}

// 记录调用参数，并可选地执行 fetch / revalidate。
class RecordingMetadataCache final : public IMetadataCache {
public:
  bool invoke_fetch = false;
  bool invoke_revalidate = false;
  int calls = 0;
  std::string last_kind;
  MetadataCacheKey last_key;
  MetadataCacheConfig last_config{std::chrono::milliseconds{0}};

  Result<std::shared_ptr<const Track>>
  get_track(const MetadataCacheKey &key, const MetadataCacheConfig &config,
            std::function<Result<Track>()> fetch,
            std::function<Result<Track>(RequestCancel &)> revalidate) override {
    return handle("track", key, config, std::move(fetch),
                  std::move(revalidate));
  }

  Result<std::shared_ptr<const Album>>
  get_album(const MetadataCacheKey &key, const MetadataCacheConfig &config,
            std::function<Result<Album>()> fetch,
            std::function<Result<Album>(RequestCancel &)> revalidate) override {
    return handle("album", key, config, std::move(fetch),
                  std::move(revalidate));
  }

  Result<std::shared_ptr<const Artist>>
  get_artist(const MetadataCacheKey &key, const MetadataCacheConfig &config,
             std::function<Result<Artist>()> fetch,
             std::function<Result<Artist>(RequestCancel &)> revalidate) override {
    return handle("artist", key, config, std::move(fetch),
                  std::move(revalidate));
  }

  Result<std::shared_ptr<const AlbumInfo>>
  get_album_info(
      const MetadataCacheKey &key, const MetadataCacheConfig &config,
      std::function<Result<AlbumInfo>()> fetch,
      std::function<Result<AlbumInfo>(RequestCancel &)> revalidate) override {
    return handle("album_info", key, config, std::move(fetch),
                  std::move(revalidate));
  }

  Result<std::shared_ptr<const ArtistInfo>>
  get_artist_info(
      const MetadataCacheKey &key, const MetadataCacheConfig &config,
      std::function<Result<ArtistInfo>()> fetch,
      std::function<Result<ArtistInfo>(RequestCancel &)> revalidate) override {
    return handle("artist_info", key, config, std::move(fetch),
                  std::move(revalidate));
  }

  Result<std::shared_ptr<const Playlist>>
  get_playlist(
      const MetadataCacheKey &key, const MetadataCacheConfig &config,
      std::function<Result<Playlist>()> fetch,
      std::function<Result<Playlist>(RequestCancel &)> revalidate) override {
    return handle("playlist", key, config, std::move(fetch),
                  std::move(revalidate));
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
      std::function<Result<Track>(RequestCancel &)> revalidate;
      if (batch_revalidate) {
        revalidate = [batch_revalidate, key](RequestCancel &cancel) {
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

  void invalidate(const MetadataCacheKey &key) override {
    ++invalidations;
    last_invalidated = key;
  }

  int invalidations = 0;
  MetadataCacheKey last_invalidated;

private:
  template <typename T>
  Result<std::shared_ptr<const T>>
  handle(const char *kind, const MetadataCacheKey &key,
         const MetadataCacheConfig &config, std::function<Result<T>()> fetch,
         std::function<Result<T>(RequestCancel &)> revalidate) {
    ++calls;
    last_kind = kind;
    last_key = key;
    last_config = config;

    if (invoke_fetch) {
      auto fetched = fetch();
      if (!fetched.ok()) {
        return Result<std::shared_ptr<const T>>::failure(
            std::move(fetched.error()));
      }
      return Result<std::shared_ptr<const T>>::success(
          std::make_shared<T>(std::move(fetched.value())));
    }
    if (invoke_revalidate) {
      RequestCancel cancel;
      auto refreshed = revalidate(cancel);
      if (!refreshed.ok()) {
        return Result<std::shared_ptr<const T>>::failure(
            std::move(refreshed.error()));
      }
      return Result<std::shared_ptr<const T>>::success(
          std::make_shared<T>(std::move(refreshed.value())));
    }
    return Result<std::shared_ptr<const T>>::success(std::make_shared<T>());
  }
};

struct FakeClock {
  std::chrono::steady_clock::time_point current{};
  void advance(int ms) { current += std::chrono::milliseconds(ms); }
};

// 手动任务池：验证线程不在后台跑，由测试决定何时执行/丢弃。
class ManualTaskPool final : public musicd::ITaskPool {
public:
  musicd::SubmitOutcome submit(musicd::Task task,
                               const musicd::WorkOptions &) override {
    tasks_.push_back(std::move(task));
    return musicd::SubmitOutcome::Accepted;
  }

  void stop() override { stopping_ = true; }

  musicd::TaskPoolStats stats() const override {
    musicd::TaskPoolStats result;
    result.workers = 1;
    result.capacity = capacity_;
    result.queued = tasks_.size();
    result.active = 0;
    result.completed = completed_;
    result.rejected = 0;
    result.timed_out = 0;
    return result;
  }

  std::size_t workers() const override { return 1; }
  std::size_t capacity() const override { return capacity_; }

  bool run_next() {
    if (tasks_.empty()) {
      return false;
    }
    auto task = std::move(tasks_.front());
    tasks_.pop_front();
    RequestCancel cancel;
    task(cancel);
    ++completed_;
    return true;
  }

  std::size_t queued() const { return tasks_.size(); }

private:
  std::deque<musicd::Task> tasks_;
  std::size_t capacity_ = 8;
  std::size_t completed_ = 0;
  bool stopping_ = false;
};

struct LibraryFixture {
  std::shared_ptr<api_enhanced::FakeNeteaseTransport> transport =
      std::make_shared<api_enhanced::FakeNeteaseTransport>();
  std::shared_ptr<api_enhanced::NeteaseClient> client;
  std::shared_ptr<NeteaseLibrary> library;

  LibraryFixture(std::shared_ptr<IMetadataCache> metadata_cache,
                 std::chrono::milliseconds ttl) {
    client = std::make_shared<api_enhanced::NeteaseClient>(
        transport, api_enhanced::NeteaseClientOptions{});
    library = std::make_shared<NeteaseLibrary>(
        "netease-main", "Netease", client, "", nullptr,
        std::move(metadata_cache), ttl);
  }
};

TEST(NeteaseMetadataCacheTest, AllSixGettersUseModelNamespaceAndFullRef) {
  auto cache = std::make_shared<RecordingMetadataCache>();
  LibraryFixture fixture(cache, std::chrono::milliseconds{1000});

  const auto track_ref = make_ref(EntityType::Track, "101");
  auto track = fixture.library->get_track(track_ref, CallContext{});
  ASSERT_TRUE(track.ok()) << track.error().message;
  EXPECT_EQ(cache->last_kind, "track");
  EXPECT_EQ(cache->last_key.ns, "track");
  EXPECT_EQ(cache->last_key.id, "netease-main:track:101");
  EXPECT_EQ(cache->last_config.ttl, std::chrono::milliseconds{1000});
  EXPECT_TRUE(cache->last_config.enabled);

  const auto album_ref = make_ref(EntityType::Album, "202");
  auto album = fixture.library->get_album(album_ref, CallContext{});
  ASSERT_TRUE(album.ok()) << album.error().message;
  EXPECT_EQ(cache->last_kind, "album");
  EXPECT_EQ(cache->last_key.ns, "album");
  EXPECT_EQ(cache->last_key.id, "netease-main:album:202");

  const auto artist_ref = make_ref(EntityType::Artist, "303");
  auto artist = fixture.library->get_artist(artist_ref, CallContext{});
  ASSERT_TRUE(artist.ok()) << artist.error().message;
  EXPECT_EQ(cache->last_kind, "artist");
  EXPECT_EQ(cache->last_key.ns, "artist");
  EXPECT_EQ(cache->last_key.id, "netease-main:artist:303");

  auto album_info = fixture.library->get_album_info(album_ref, CallContext{});
  ASSERT_TRUE(album_info.ok()) << album_info.error().message;
  EXPECT_EQ(cache->last_kind, "album_info");
  EXPECT_EQ(cache->last_key.ns, "album_info");
  EXPECT_EQ(cache->last_key.id, "netease-main:album:202");

  auto artist_info = fixture.library->get_artist_info(artist_ref, CallContext{});
  ASSERT_TRUE(artist_info.ok()) << artist_info.error().message;
  EXPECT_EQ(cache->last_kind, "artist_info");
  EXPECT_EQ(cache->last_key.ns, "artist_info");
  EXPECT_EQ(cache->last_key.id, "netease-main:artist:303");

  const auto playlist_ref = make_ref(EntityType::Playlist, "404");
  auto playlist = fixture.library->get_playlist(playlist_ref, CallContext{});
  ASSERT_TRUE(playlist.ok()) << playlist.error().message;
  EXPECT_EQ(cache->last_kind, "playlist");
  EXPECT_EQ(cache->last_key.ns, "playlist");
  EXPECT_EQ(cache->last_key.id, "netease-main:playlist:404");

  EXPECT_EQ(cache->calls, 6);
}

TEST(NeteaseMetadataCacheTest, TrackFetchAndRevalidateCallbacksUseUpstream) {
  auto cache = std::make_shared<RecordingMetadataCache>();
  LibraryFixture fixture(cache, std::chrono::milliseconds{1000});
  fixture.transport->set_reply(
      "/song/detail", {true, kSongOne, media_library::ErrorCode::Internal});

  const auto ref = make_ref(EntityType::Track, "101");
  cache->invoke_fetch = true;
  auto fetched = fixture.library->get_track(ref, CallContext{});
  ASSERT_TRUE(fetched.ok()) << fetched.error().message;
  EXPECT_EQ(fetched.value().title, "one");
  EXPECT_EQ(fixture.transport->request_count("/song/detail"), 1);

  fixture.transport->set_reply(
      "/song/detail", {true, kSongNew, media_library::ErrorCode::Internal});
  cache->invoke_fetch = false;
  cache->invoke_revalidate = true;
  auto refreshed = fixture.library->get_track(ref, CallContext{});
  ASSERT_TRUE(refreshed.ok()) << refreshed.error().message;
  EXPECT_EQ(refreshed.value().title, "new");
  EXPECT_EQ(fixture.transport->request_count("/song/detail"), 2);
}

TEST(NeteaseMetadataCacheTest, NullCacheFallsBackToUpstreamEveryTime) {
  LibraryFixture fixture(nullptr, std::chrono::milliseconds{1000});
  fixture.transport->set_reply(
      "/song/detail", {true, kSongOne, media_library::ErrorCode::Internal});

  const auto ref = make_ref(EntityType::Track, "101");
  auto first = fixture.library->get_track(ref, CallContext{});
  ASSERT_TRUE(first.ok()) << first.error().message;
  auto second = fixture.library->get_track(ref, CallContext{});
  ASSERT_TRUE(second.ok()) << second.error().message;

  EXPECT_EQ(first.value().title, "one");
  EXPECT_EQ(second.value().title, "one");
  EXPECT_EQ(fixture.transport->request_count("/song/detail"), 2);
}

struct RealCacheFixture {
  FakeClock clock;
  std::shared_ptr<ManualTaskPool> pool = std::make_shared<ManualTaskPool>();
  std::shared_ptr<IMetadataCache> cache;
  std::shared_ptr<api_enhanced::FakeNeteaseTransport> transport =
      std::make_shared<api_enhanced::FakeNeteaseTransport>();
  std::shared_ptr<api_enhanced::NeteaseClient> client;
  std::shared_ptr<NeteaseLibrary> library;

  explicit RealCacheFixture(std::chrono::milliseconds ttl) {
    MetadataCacheOptions options;
    options.now = [this] { return clock.current; };
    cache = media_library::make_metadata_cache(pool, options);
    client = std::make_shared<api_enhanced::NeteaseClient>(
        transport, api_enhanced::NeteaseClientOptions{});
    library = std::make_shared<NeteaseLibrary>(
        "netease-main", "Netease", client, "", nullptr, cache, ttl);
  }
};

TEST(NeteaseMetadataCacheTest, RealCacheServesStaleAndRefreshesInBackground) {
  RealCacheFixture fixture(std::chrono::milliseconds{1000});
  fixture.transport->set_reply(
      "/song/detail", {true, kSongOne, media_library::ErrorCode::Internal});
  const auto ref = make_ref(EntityType::Track, "101");

  auto miss = fixture.library->get_track(ref, CallContext{});
  ASSERT_TRUE(miss.ok()) << miss.error().message;
  EXPECT_EQ(miss.value().title, "one");
  EXPECT_EQ(fixture.transport->request_count("/song/detail"), 1);

  auto hit = fixture.library->get_track(ref, CallContext{});
  ASSERT_TRUE(hit.ok()) << hit.error().message;
  EXPECT_EQ(hit.value().title, "one");
  EXPECT_EQ(fixture.transport->request_count("/song/detail"), 1);

  fixture.transport->set_reply(
      "/song/detail", {true, kSongNew, media_library::ErrorCode::Internal});
  fixture.clock.advance(1000);
  auto stale = fixture.library->get_track(ref, CallContext{});
  ASSERT_TRUE(stale.ok()) << stale.error().message;
  EXPECT_EQ(stale.value().title, "one");
  EXPECT_EQ(fixture.transport->request_count("/song/detail"), 1);
  EXPECT_EQ(fixture.pool->queued(), 1u);

  ASSERT_TRUE(fixture.pool->run_next());
  EXPECT_EQ(fixture.transport->request_count("/song/detail"), 2);

  auto refreshed = fixture.library->get_track(ref, CallContext{});
  ASSERT_TRUE(refreshed.ok()) << refreshed.error().message;
  EXPECT_EQ(refreshed.value().title, "new");
  EXPECT_EQ(fixture.transport->request_count("/song/detail"), 2);
}

TEST(NeteaseMetadataCacheTest, ZeroTtlBypassesMetadataCache) {
  RealCacheFixture fixture(std::chrono::milliseconds{0});
  fixture.transport->set_reply(
      "/song/detail", {true, kSongOne, media_library::ErrorCode::Internal});
  const auto ref = make_ref(EntityType::Track, "101");

  auto first = fixture.library->get_track(ref, CallContext{});
  ASSERT_TRUE(first.ok()) << first.error().message;
  auto second = fixture.library->get_track(ref, CallContext{});
  ASSERT_TRUE(second.ok()) << second.error().message;

  EXPECT_EQ(fixture.transport->request_count("/song/detail"), 2);
  EXPECT_EQ(fixture.pool->queued(), 0u);
}

TEST(NeteaseMetadataCacheTest, ClientJsonCacheIsDisabled) {
  auto transport = std::make_shared<api_enhanced::FakeNeteaseTransport>();
  transport->set_reply(
      "/song/detail", {true, kSongOne, media_library::ErrorCode::Internal});
  api_enhanced::NeteaseClient client(transport,
                                     api_enhanced::NeteaseClientOptions{});

  auto first = client.song_detail({101}, CallContext{});
  ASSERT_TRUE(first.ok()) << first.error().message;
  auto second = client.song_detail({101}, CallContext{});
  ASSERT_TRUE(second.ok()) << second.error().message;

  EXPECT_EQ(transport->request_count("/song/detail"), 2);
}

} // namespace
