// 内存元数据缓存测试：用可控时钟和手动任务池验证命中、过期、验证去重、
// 任务丢弃/取消以及 LRU 淘汰等行为。

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "cache/metadata_cache.h"

namespace {

class FakeTaskPool final : public musicd::ITaskPool {
public:
  musicd::SubmitOutcome submit(musicd::Task task,
                               const musicd::WorkOptions &options) override {
    (void)options;
    if (stopping_) {
      ++rejected_;
      return musicd::SubmitOutcome::Stopping;
    }
    if (queue_full_) {
      ++rejected_;
      return musicd::SubmitOutcome::QueueFull;
    }
    tasks_.push_back(std::move(task));
    return musicd::SubmitOutcome::Accepted;
  }

  void stop() override {
    stopping_ = true;
    while (!tasks_.empty()) {
      tasks_.pop_front();
      ++rejected_;
    }
  }

  musicd::TaskPoolStats stats() const override {
    musicd::TaskPoolStats result;
    result.workers = 1;
    result.capacity = capacity_;
    result.queued = tasks_.size();
    result.active = 0;
    result.completed = completed_;
    result.rejected = rejected_;
    result.timed_out = 0;
    return result;
  }

  std::size_t workers() const override { return 1; }
  std::size_t capacity() const override { return capacity_; }

  bool run_next(musicd::RequestCancel &cancel) {
    if (tasks_.empty()) {
      return false;
    }
    auto task = std::move(tasks_.front());
    tasks_.pop_front();
    task(cancel);
    ++completed_;
    return true;
  }

  bool run_next() {
    musicd::RequestCancel cancel;
    return run_next(cancel);
  }

  bool run_next_cancelled() {
    musicd::RequestCancel cancel;
    cancel.cancel(musicd::StopReason::ClientGone);
    return run_next(cancel);
  }

  bool drop_next() {
    if (tasks_.empty()) {
      return false;
    }
    tasks_.pop_front();
    ++rejected_;
    return true;
  }

  void set_queue_full(bool full) { queue_full_ = full; }

  std::size_t queued() const { return tasks_.size(); }

private:
  std::deque<musicd::Task> tasks_;
  std::size_t capacity_ = 8;
  std::size_t rejected_ = 0;
  std::size_t completed_ = 0;
  bool queue_full_ = false;
  bool stopping_ = false;
};

struct FakeClock {
  std::chrono::steady_clock::time_point current{};

  void advance(int ms) { current += std::chrono::milliseconds(ms); }
};

class TestContext {
public:
  explicit TestContext(std::size_t max_entries = 4096)
      : pool(std::make_shared<FakeTaskPool>()) {
    media_library::MetadataCacheOptions options;
    options.max_entries = max_entries;
    options.now = [this] { return clock.current; };
    cache = media_library::make_metadata_cache(pool, options);
  }

  void advance(int ms) { clock.advance(ms); }

  FakeClock clock;
  std::shared_ptr<FakeTaskPool> pool;
  std::shared_ptr<media_library::IMetadataCache> cache;
};

media_library::MetadataCacheKey make_key(std::string ns, std::string id) {
  return {std::move(ns), std::move(id)};
}

media_library::MetadataCacheConfig make_config(int ttl_ms,
                                               bool enabled = true) {
  return media_library::MetadataCacheConfig(std::chrono::milliseconds(ttl_ms),
                                            enabled);
}

media_library::SourceRef make_ref(media_library::EntityType type,
                                  std::string id) {
  media_library::SourceRef ref;
  ref.library_id = "lib";
  ref.entity_type = type;
  ref.entity_id = std::move(id);
  return ref;
}

media_library::Track make_track(std::string id, std::string title) {
  media_library::Track track;
  track.ref = make_ref(media_library::EntityType::Track, std::move(id));
  track.title = std::move(title);
  return track;
}

media_library::Album make_album(std::string id, std::string title) {
  media_library::Album album;
  album.ref = make_ref(media_library::EntityType::Album, std::move(id));
  album.title = std::move(title);
  return album;
}

media_library::Artist make_artist(std::string id, std::string name) {
  media_library::Artist artist;
  artist.ref = make_ref(media_library::EntityType::Artist, std::move(id));
  artist.name = std::move(name);
  return artist;
}

media_library::AlbumInfo make_album_info(std::string id,
                                         std::string description) {
  media_library::AlbumInfo info;
  info.ref = make_ref(media_library::EntityType::Album, std::move(id));
  info.description = std::move(description);
  return info;
}

media_library::ArtistInfo make_artist_info(std::string id,
                                           std::string description) {
  media_library::ArtistInfo info;
  info.ref = make_ref(media_library::EntityType::Artist, std::move(id));
  info.description = std::move(description);
  return info;
}

media_library::Playlist make_playlist(std::string id, std::string name) {
  media_library::Playlist playlist;
  playlist.ref = make_ref(media_library::EntityType::Playlist, std::move(id));
  playlist.name = std::move(name);
  playlist.tracks.push_back(make_track("t1", "one"));
  return playlist;
}

// 同一个回调同时可用于同步 fetch 和后台 revalidate；后台版本忽略取消令牌。
template <typename T> struct FetchAndRevalidate {
  std::function<media_library::Result<T>()> fn;

  media_library::Result<T> operator()() const { return fn(); }
  media_library::Result<T> operator()(musicd::RequestCancel &) const {
    return fn();
  }
};

FetchAndRevalidate<media_library::Track>
track_fetch(std::string id, std::string title, int &count) {
  return {[id = std::move(id), title = std::move(title), &count] {
    ++count;
    return media_library::Result<media_library::Track>::success(
        make_track(id, title));
  }};
}

FetchAndRevalidate<media_library::Album>
album_fetch(std::string id, std::string title, int &count) {
  return {[id = std::move(id), title = std::move(title), &count] {
    ++count;
    return media_library::Result<media_library::Album>::success(
        make_album(id, title));
  }};
}

TEST(MetadataCacheTest, MissThenFreshHit) {
  TestContext ctx;
  int fetch_count = 0;
  int revalidate_count = 0;
  auto fetch = track_fetch("t1", "one", fetch_count);
  auto revalidate = track_fetch("t1", "new", revalidate_count);
  const auto key = make_key("lib", "t1");

  auto first = ctx.cache->get_track(key, make_config(1000), fetch, revalidate);
  ASSERT_TRUE(first.ok()) << first.error().message;
  EXPECT_EQ(first.value()->title, "one");
  EXPECT_EQ(fetch_count, 1);

  ctx.advance(999);
  auto second = ctx.cache->get_track(key, make_config(1000), fetch, revalidate);
  ASSERT_TRUE(second.ok()) << second.error().message;
  EXPECT_EQ(second.value()->title, "one");
  EXPECT_EQ(fetch_count, 1);
  EXPECT_EQ(revalidate_count, 0);
  EXPECT_EQ(ctx.pool->queued(), 0u);
}

TEST(MetadataCacheTest, StaleHitReturnsOldAndValidatesOnce) {
  TestContext ctx;
  int fetch_count = 0;
  int revalidate_count = 0;
  auto fetch = track_fetch("t1", "old", fetch_count);
  auto revalidate = track_fetch("t1", "new", revalidate_count);
  const auto key = make_key("lib", "t1");

  auto first = ctx.cache->get_track(key, make_config(1000), fetch, revalidate);
  ASSERT_TRUE(first.ok()) << first.error().message;
  ctx.advance(1000);

  auto stale = ctx.cache->get_track(key, make_config(1000), fetch, revalidate);
  ASSERT_TRUE(stale.ok()) << stale.error().message;
  EXPECT_EQ(stale.value()->title, "old");
  EXPECT_EQ(ctx.pool->queued(), 1u);

  auto stale_again =
      ctx.cache->get_track(key, make_config(1000), fetch, revalidate);
  ASSERT_TRUE(stale_again.ok()) << stale_again.error().message;
  EXPECT_EQ(stale_again.value()->title, "old");
  EXPECT_EQ(ctx.pool->queued(), 1u);
  EXPECT_EQ(revalidate_count, 0);

  ASSERT_TRUE(ctx.pool->run_next());
  EXPECT_EQ(revalidate_count, 1);
  EXPECT_EQ(ctx.pool->queued(), 0u);

  auto fresh = ctx.cache->get_track(key, make_config(1000), fetch, revalidate);
  ASSERT_TRUE(fresh.ok()) << fresh.error().message;
  EXPECT_EQ(fresh.value()->title, "new");
  EXPECT_EQ(fetch_count, 1);
}

TEST(MetadataCacheTest, ValidationFailureKeepsOldValueAndAllowsRetry) {
  TestContext ctx;
  int fetch_count = 0;
  int failure_count = 0;
  int success_count = 0;
  auto fetch = track_fetch("t1", "old", fetch_count);
  auto failure = [&](musicd::RequestCancel &) {
    ++failure_count;
    return media_library::Result<media_library::Track>::failure(
        media_library::Error::make(media_library::ErrorCode::ProviderUnavailable,
                                   "down"));
  };
  auto success = track_fetch("t1", "new", success_count);
  const auto key = make_key("lib", "t1");

  auto first = ctx.cache->get_track(key, make_config(0), fetch, success);
  ASSERT_TRUE(first.ok()) << first.error().message;

  auto stale = ctx.cache->get_track(key, make_config(0), fetch, failure);
  ASSERT_TRUE(stale.ok()) << stale.error().message;
  EXPECT_EQ(stale.value()->title, "old");
  EXPECT_EQ(ctx.pool->queued(), 1u);

  ASSERT_TRUE(ctx.pool->run_next());
  EXPECT_EQ(failure_count, 1);
  EXPECT_EQ(ctx.pool->queued(), 0u);

  auto retry = ctx.cache->get_track(key, make_config(0), fetch, success);
  ASSERT_TRUE(retry.ok()) << retry.error().message;
  EXPECT_EQ(retry.value()->title, "old");
  EXPECT_EQ(ctx.pool->queued(), 1u);

  ASSERT_TRUE(ctx.pool->run_next());
  EXPECT_EQ(success_count, 1);

  auto fresh = ctx.cache->get_track(key, make_config(1000), fetch, success);
  ASSERT_TRUE(fresh.ok()) << fresh.error().message;
  EXPECT_EQ(fresh.value()->title, "new");
  EXPECT_EQ(fetch_count, 1);
}

TEST(MetadataCacheTest, QueueFullDropsValidationAndAllowsRetry) {
  TestContext ctx;
  int fetch_count = 0;
  int revalidate_count = 0;
  auto fetch = track_fetch("t1", "old", fetch_count);
  auto revalidate = track_fetch("t1", "new", revalidate_count);
  const auto key = make_key("lib", "t1");

  auto first = ctx.cache->get_track(key, make_config(0), fetch, revalidate);
  ASSERT_TRUE(first.ok()) << first.error().message;

  ctx.pool->set_queue_full(true);
  auto stale = ctx.cache->get_track(key, make_config(0), fetch, revalidate);
  ASSERT_TRUE(stale.ok()) << stale.error().message;
  EXPECT_EQ(stale.value()->title, "old");
  EXPECT_EQ(ctx.pool->queued(), 0u);

  ctx.pool->set_queue_full(false);
  auto retry = ctx.cache->get_track(key, make_config(0), fetch, revalidate);
  ASSERT_TRUE(retry.ok()) << retry.error().message;
  EXPECT_EQ(retry.value()->title, "old");
  EXPECT_EQ(ctx.pool->queued(), 1u);

  ASSERT_TRUE(ctx.pool->run_next());
  auto fresh = ctx.cache->get_track(key, make_config(1000), fetch, revalidate);
  ASSERT_TRUE(fresh.ok()) << fresh.error().message;
  EXPECT_EQ(fresh.value()->title, "new");
}

TEST(MetadataCacheTest, StoppingDropsValidation) {
  TestContext ctx;
  int fetch_count = 0;
  int revalidate_count = 0;
  auto fetch = track_fetch("t1", "old", fetch_count);
  auto revalidate = track_fetch("t1", "new", revalidate_count);
  const auto key = make_key("lib", "t1");

  auto first = ctx.cache->get_track(key, make_config(0), fetch, revalidate);
  ASSERT_TRUE(first.ok()) << first.error().message;

  ctx.pool->stop();
  auto stale = ctx.cache->get_track(key, make_config(0), fetch, revalidate);
  ASSERT_TRUE(stale.ok()) << stale.error().message;
  EXPECT_EQ(stale.value()->title, "old");
  EXPECT_EQ(ctx.pool->queued(), 0u);
  EXPECT_EQ(revalidate_count, 0);
}

TEST(MetadataCacheTest, DroppedTaskClearsPending) {
  TestContext ctx;
  int fetch_count = 0;
  int revalidate_count = 0;
  auto fetch = track_fetch("t1", "old", fetch_count);
  auto revalidate = track_fetch("t1", "new", revalidate_count);
  const auto key = make_key("lib", "t1");

  auto first = ctx.cache->get_track(key, make_config(0), fetch, revalidate);
  ASSERT_TRUE(first.ok()) << first.error().message;

  auto stale = ctx.cache->get_track(key, make_config(0), fetch, revalidate);
  ASSERT_TRUE(stale.ok()) << stale.error().message;
  EXPECT_EQ(ctx.pool->queued(), 1u);

  ASSERT_TRUE(ctx.pool->drop_next());
  EXPECT_EQ(ctx.pool->queued(), 0u);

  auto retry = ctx.cache->get_track(key, make_config(0), fetch, revalidate);
  ASSERT_TRUE(retry.ok()) << retry.error().message;
  EXPECT_EQ(ctx.pool->queued(), 1u);

  ASSERT_TRUE(ctx.pool->run_next());
  auto fresh = ctx.cache->get_track(key, make_config(1000), fetch, revalidate);
  ASSERT_TRUE(fresh.ok()) << fresh.error().message;
  EXPECT_EQ(fresh.value()->title, "new");
}

TEST(MetadataCacheTest, CancelledTaskDoesNotRevalidate) {
  TestContext ctx;
  int fetch_count = 0;
  int revalidate_count = 0;
  auto fetch = track_fetch("t1", "old", fetch_count);
  auto revalidate = track_fetch("t1", "new", revalidate_count);
  const auto key = make_key("lib", "t1");

  auto first = ctx.cache->get_track(key, make_config(0), fetch, revalidate);
  ASSERT_TRUE(first.ok()) << first.error().message;

  auto stale = ctx.cache->get_track(key, make_config(0), fetch, revalidate);
  ASSERT_TRUE(stale.ok()) << stale.error().message;
  EXPECT_EQ(ctx.pool->queued(), 1u);

  ASSERT_TRUE(ctx.pool->run_next_cancelled());
  EXPECT_EQ(revalidate_count, 0);
  EXPECT_EQ(ctx.pool->queued(), 0u);

  auto retry = ctx.cache->get_track(key, make_config(0), fetch, revalidate);
  ASSERT_TRUE(retry.ok()) << retry.error().message;
  EXPECT_EQ(ctx.pool->queued(), 1u);
}

TEST(MetadataCacheTest, CancelAfterRevalidateDiscardsResult) {
  TestContext ctx;
  int fetch_count = 0;
  int revalidate_count = 0;
  auto fetch = track_fetch("t1", "old", fetch_count);
  musicd::RequestCancel cancel;
  auto revalidate = [&](musicd::RequestCancel &) {
    ++revalidate_count;
    cancel.cancel(musicd::StopReason::ClientGone);
    return media_library::Result<media_library::Track>::success(
        make_track("t1", "new"));
  };
  const auto key = make_key("lib", "t1");

  auto first = ctx.cache->get_track(key, make_config(0), fetch, revalidate);
  ASSERT_TRUE(first.ok()) << first.error().message;

  auto stale = ctx.cache->get_track(key, make_config(0), fetch, revalidate);
  ASSERT_TRUE(stale.ok()) << stale.error().message;
  EXPECT_EQ(ctx.pool->queued(), 1u);

  ASSERT_TRUE(ctx.pool->run_next(cancel));
  EXPECT_EQ(revalidate_count, 1);
  EXPECT_EQ(ctx.pool->queued(), 0u);

  auto after = ctx.cache->get_track(key, make_config(1000), fetch, revalidate);
  ASSERT_TRUE(after.ok()) << after.error().message;
  EXPECT_EQ(after.value()->title, "old");
  EXPECT_EQ(fetch_count, 1);
}

TEST(MetadataCacheTest, DisabledConfigBypassesCache) {
  TestContext ctx;
  int bypass_count = 0;
  int cached_count = 0;
  int unused_count = 0;
  auto bypass = track_fetch("t1", "bypass", bypass_count);
  std::function<media_library::Result<media_library::Track>(
      musicd::RequestCancel &)>
      no_revalidate;
  const auto key = make_key("lib", "t1");

  auto first =
      ctx.cache->get_track(key, make_config(1000, false), bypass, no_revalidate);
  ASSERT_TRUE(first.ok()) << first.error().message;
  EXPECT_EQ(first.value()->title, "bypass");

  auto second =
      ctx.cache->get_track(key, make_config(1000, false), bypass, no_revalidate);
  ASSERT_TRUE(second.ok()) << second.error().message;
  EXPECT_EQ(second.value()->title, "bypass");
  EXPECT_EQ(bypass_count, 2);

  auto cached = track_fetch("t1", "cached", cached_count);
  auto revalidate = track_fetch("t1", "unused", unused_count);
  auto third = ctx.cache->get_track(key, make_config(1000), cached, revalidate);
  ASSERT_TRUE(third.ok()) << third.error().message;
  EXPECT_EQ(third.value()->title, "cached");
  EXPECT_EQ(cached_count, 1);
  EXPECT_EQ(ctx.pool->queued(), 0u);
}

TEST(MetadataCacheTest, EmptyCallbacks) {
  TestContext ctx;
  int fetch_count = 0;
  auto fetch = track_fetch("t1", "one", fetch_count);
  std::function<media_library::Result<media_library::Track>()> no_fetch;
  std::function<media_library::Result<media_library::Track>(
      musicd::RequestCancel &)>
      no_revalidate;
  const auto key = make_key("lib", "t1");

  auto missing_fetch =
      ctx.cache->get_track(key, make_config(1000), no_fetch, fetch);
  ASSERT_FALSE(missing_fetch.ok());
  EXPECT_EQ(missing_fetch.error().code,
            media_library::ErrorCode::InvalidRequest);

  auto missing_revalidate =
      ctx.cache->get_track(key, make_config(1000), fetch, no_revalidate);
  ASSERT_FALSE(missing_revalidate.ok());
  EXPECT_EQ(missing_revalidate.error().code,
            media_library::ErrorCode::InvalidRequest);
  EXPECT_EQ(fetch_count, 0);

  auto disabled =
      ctx.cache->get_track(key, make_config(1000, false), fetch, no_revalidate);
  ASSERT_TRUE(disabled.ok()) << disabled.error().message;
  EXPECT_EQ(disabled.value()->title, "one");
  EXPECT_EQ(fetch_count, 1);
}

TEST(MetadataCacheTest, NonPositiveTtlIsAlwaysStale) {
  TestContext ctx;
  int fetch_count = 0;
  int revalidate_count = 0;
  auto fetch = track_fetch("t1", "old", fetch_count);
  auto revalidate = track_fetch("t1", "new", revalidate_count);
  const auto key = make_key("lib", "t1");

  auto first = ctx.cache->get_track(key, make_config(1000), fetch, revalidate);
  ASSERT_TRUE(first.ok()) << first.error().message;

  auto zero = ctx.cache->get_track(key, make_config(0), fetch, revalidate);
  ASSERT_TRUE(zero.ok()) << zero.error().message;
  EXPECT_EQ(zero.value()->title, "old");
  EXPECT_EQ(ctx.pool->queued(), 1u);

  auto negative = ctx.cache->get_track(key, make_config(-5), fetch, revalidate);
  ASSERT_TRUE(negative.ok()) << negative.error().message;
  EXPECT_EQ(negative.value()->title, "old");
  EXPECT_EQ(ctx.pool->queued(), 1u);
  EXPECT_EQ(fetch_count, 1);
}

TEST(MetadataCacheTest, LruEvictsLeastRecentlyHit) {
  TestContext ctx(2);
  int fetch_a = 0;
  int fetch_b = 0;
  int fetch_c = 0;
  int unused = 0;
  auto revalidate = track_fetch("unused", "unused", unused);
  const auto key_a = make_key("lib", "a");
  const auto key_b = make_key("lib", "b");
  const auto key_c = make_key("lib", "c");

  auto a = ctx.cache->get_track(key_a, make_config(1000),
                                track_fetch("a", "a", fetch_a), revalidate);
  ASSERT_TRUE(a.ok()) << a.error().message;
  auto b = ctx.cache->get_track(key_b, make_config(1000),
                                track_fetch("b", "b", fetch_b), revalidate);
  ASSERT_TRUE(b.ok()) << b.error().message;

  auto hit_a = ctx.cache->get_track(key_a, make_config(1000),
                                    track_fetch("a", "a", fetch_a), revalidate);
  ASSERT_TRUE(hit_a.ok()) << hit_a.error().message;
  auto c = ctx.cache->get_track(key_c, make_config(1000),
                                track_fetch("c", "c", fetch_c), revalidate);
  ASSERT_TRUE(c.ok()) << c.error().message;

  auto hit_a_again =
      ctx.cache->get_track(key_a, make_config(1000),
                           track_fetch("a", "a", fetch_a), revalidate);
  ASSERT_TRUE(hit_a_again.ok()) << hit_a_again.error().message;
  auto miss_b = ctx.cache->get_track(key_b, make_config(1000),
                                     track_fetch("b", "b", fetch_b), revalidate);
  ASSERT_TRUE(miss_b.ok()) << miss_b.error().message;

  EXPECT_EQ(fetch_a, 1);
  EXPECT_EQ(fetch_b, 2);
  EXPECT_EQ(fetch_c, 1);
  EXPECT_EQ(unused, 0);
}

TEST(MetadataCacheTest, ModelTypesDoNotCollide) {
  TestContext ctx;
  int track_count = 0;
  int album_count = 0;
  int unused = 0;
  const auto key = make_key("lib", "same");
  auto track_revalidate = track_fetch("same", "unused", unused);
  auto album_revalidate = album_fetch("same", "unused", unused);

  auto track = ctx.cache->get_track(
      key, make_config(1000), track_fetch("same", "track", track_count),
      track_revalidate);
  ASSERT_TRUE(track.ok()) << track.error().message;
  auto album = ctx.cache->get_album(
      key, make_config(1000), album_fetch("same", "album", album_count),
      album_revalidate);
  ASSERT_TRUE(album.ok()) << album.error().message;
  EXPECT_EQ(track.value()->title, "track");
  EXPECT_EQ(album.value()->title, "album");

  auto track_hit = ctx.cache->get_track(
      key, make_config(1000), track_fetch("same", "track", track_count),
      track_revalidate);
  ASSERT_TRUE(track_hit.ok()) << track_hit.error().message;
  auto album_hit = ctx.cache->get_album(
      key, make_config(1000), album_fetch("same", "album", album_count),
      album_revalidate);
  ASSERT_TRUE(album_hit.ok()) << album_hit.error().message;

  EXPECT_EQ(track_count, 1);
  EXPECT_EQ(album_count, 1);
  EXPECT_EQ(unused, 0);
}

TEST(MetadataCacheTest, AllModelGetters) {
  TestContext ctx;
  int track_count = 0;
  int album_count = 0;
  int artist_count = 0;
  int album_info_count = 0;
  int artist_info_count = 0;
  int playlist_count = 0;

  auto track = track_fetch("t1", "track", track_count);
  auto album = album_fetch("al1", "album", album_count);
  FetchAndRevalidate<media_library::Artist> artist{[&] {
    ++artist_count;
    return media_library::Result<media_library::Artist>::success(
        make_artist("ar1", "artist"));
  }};
  FetchAndRevalidate<media_library::AlbumInfo> album_info{[&] {
    ++album_info_count;
    return media_library::Result<media_library::AlbumInfo>::success(
        make_album_info("al1", "info"));
  }};
  FetchAndRevalidate<media_library::ArtistInfo> artist_info{[&] {
    ++artist_info_count;
    return media_library::Result<media_library::ArtistInfo>::success(
        make_artist_info("ar1", "bio"));
  }};
  FetchAndRevalidate<media_library::Playlist> playlist{[&] {
    ++playlist_count;
    return media_library::Result<media_library::Playlist>::success(
        make_playlist("p1", "playlist"));
  }};

  const auto track_key = make_key("lib", "t1");
  const auto album_key = make_key("lib", "al1");
  const auto artist_key = make_key("lib", "ar1");
  const auto playlist_key = make_key("lib", "p1");

  auto track_result =
      ctx.cache->get_track(track_key, make_config(1000), track, track);
  ASSERT_TRUE(track_result.ok()) << track_result.error().message;
  EXPECT_EQ(track_result.value()->title, "track");

  auto album_result =
      ctx.cache->get_album(album_key, make_config(1000), album, album);
  ASSERT_TRUE(album_result.ok()) << album_result.error().message;
  EXPECT_EQ(album_result.value()->title, "album");

  auto artist_result =
      ctx.cache->get_artist(artist_key, make_config(1000), artist, artist);
  ASSERT_TRUE(artist_result.ok()) << artist_result.error().message;
  EXPECT_EQ(artist_result.value()->name, "artist");

  auto album_info_result = ctx.cache->get_album_info(
      album_key, make_config(1000), album_info, album_info);
  ASSERT_TRUE(album_info_result.ok()) << album_info_result.error().message;
  EXPECT_EQ(album_info_result.value()->description, "info");

  auto artist_info_result = ctx.cache->get_artist_info(
      artist_key, make_config(1000), artist_info, artist_info);
  ASSERT_TRUE(artist_info_result.ok()) << artist_info_result.error().message;
  EXPECT_EQ(artist_info_result.value()->description, "bio");

  auto playlist_result = ctx.cache->get_playlist(
      playlist_key, make_config(1000), playlist, playlist);
  ASSERT_TRUE(playlist_result.ok()) << playlist_result.error().message;
  EXPECT_EQ(playlist_result.value()->name, "playlist");
  EXPECT_EQ(playlist_result.value()->tracks.size(), 1u);

  ASSERT_TRUE(ctx.cache
                  ->get_track(track_key, make_config(1000), track, track)
                  .ok());
  ASSERT_TRUE(ctx.cache
                  ->get_album(album_key, make_config(1000), album, album)
                  .ok());
  ASSERT_TRUE(ctx.cache
                  ->get_artist(artist_key, make_config(1000), artist, artist)
                  .ok());
  ASSERT_TRUE(ctx.cache
                  ->get_album_info(album_key, make_config(1000), album_info,
                                   album_info)
                  .ok());
  ASSERT_TRUE(ctx.cache
                  ->get_artist_info(artist_key, make_config(1000), artist_info,
                                    artist_info)
                  .ok());
  ASSERT_TRUE(ctx.cache
                  ->get_playlist(playlist_key, make_config(1000), playlist,
                                 playlist)
                  .ok());

  EXPECT_EQ(track_count, 1);
  EXPECT_EQ(album_count, 1);
  EXPECT_EQ(artist_count, 1);
  EXPECT_EQ(album_info_count, 1);
  EXPECT_EQ(artist_info_count, 1);
  EXPECT_EQ(playlist_count, 1);
}

TEST(MetadataCacheTest, ValidationSuccessDoesNotPromoteLru) {
  TestContext ctx(2);
  int fetch_a = 0;
  int fetch_b = 0;
  int fetch_c = 0;
  int revalidate_a = 0;
  const auto key_a = make_key("lib", "a");
  const auto key_b = make_key("lib", "b");
  const auto key_c = make_key("lib", "c");
  auto revalidate = track_fetch("a", "a1", revalidate_a);

  auto a = ctx.cache->get_track(key_a, make_config(1000),
                                track_fetch("a", "a0", fetch_a), revalidate);
  ASSERT_TRUE(a.ok()) << a.error().message;
  auto b = ctx.cache->get_track(key_b, make_config(1000),
                                track_fetch("b", "b0", fetch_b), revalidate);
  ASSERT_TRUE(b.ok()) << b.error().message;

  ctx.advance(1000);
  auto stale = ctx.cache->get_track(key_a, make_config(0),
                                    track_fetch("a", "a0", fetch_a), revalidate);
  ASSERT_TRUE(stale.ok()) << stale.error().message;
  EXPECT_EQ(stale.value()->title, "a0");
  EXPECT_EQ(ctx.pool->queued(), 1u);

  auto b_hit = ctx.cache->get_track(key_b, make_config(2000),
                                    track_fetch("b", "b0", fetch_b), revalidate);
  ASSERT_TRUE(b_hit.ok()) << b_hit.error().message;

  ASSERT_TRUE(ctx.pool->run_next());
  EXPECT_EQ(revalidate_a, 1);

  auto c = ctx.cache->get_track(key_c, make_config(1000),
                                track_fetch("c", "c0", fetch_c), revalidate);
  ASSERT_TRUE(c.ok()) << c.error().message;

  auto a_after = ctx.cache->get_track(key_a, make_config(1000),
                                      track_fetch("a", "a0", fetch_a),
                                      revalidate);
  ASSERT_TRUE(a_after.ok()) << a_after.error().message;
  EXPECT_EQ(a_after.value()->title, "a0");
  EXPECT_EQ(fetch_a, 2);
  EXPECT_EQ(fetch_b, 1);
  EXPECT_EQ(fetch_c, 1);
}

TEST(MetadataCacheTest, OldValidationCannotOverwriteNewFetch) {
  TestContext ctx(1);
  int fetch_a = 0;
  int fetch_b = 0;
  int revalidate_a = 0;
  auto fetch_a_fn = [&] {
    ++fetch_a;
    return media_library::Result<media_library::Track>::success(
        make_track("a", fetch_a == 1 ? "a0" : "a2"));
  };
  auto revalidate_a_fn = track_fetch("a", "a1", revalidate_a);
  auto fetch_b_fn = track_fetch("b", "b0", fetch_b);
  const auto key_a = make_key("lib", "a");
  const auto key_b = make_key("lib", "b");

  auto a0 = ctx.cache->get_track(key_a, make_config(0), fetch_a_fn,
                                 revalidate_a_fn);
  ASSERT_TRUE(a0.ok()) << a0.error().message;
  EXPECT_EQ(a0.value()->title, "a0");

  auto stale = ctx.cache->get_track(key_a, make_config(0), fetch_a_fn,
                                    revalidate_a_fn);
  ASSERT_TRUE(stale.ok()) << stale.error().message;
  EXPECT_EQ(stale.value()->title, "a0");
  EXPECT_EQ(ctx.pool->queued(), 1u);

  auto b = ctx.cache->get_track(key_b, make_config(0), fetch_b_fn,
                                revalidate_a_fn);
  ASSERT_TRUE(b.ok()) << b.error().message;
  EXPECT_EQ(b.value()->title, "b0");

  auto a2 = ctx.cache->get_track(key_a, make_config(0), fetch_a_fn,
                                 revalidate_a_fn);
  ASSERT_TRUE(a2.ok()) << a2.error().message;
  EXPECT_EQ(a2.value()->title, "a2");
  EXPECT_EQ(fetch_a, 2);

  ASSERT_TRUE(ctx.pool->run_next());
  EXPECT_EQ(revalidate_a, 1);
  EXPECT_EQ(ctx.pool->queued(), 0u);

  auto after = ctx.cache->get_track(key_a, make_config(1000), fetch_a_fn,
                                    revalidate_a_fn);
  ASSERT_TRUE(after.ok()) << after.error().message;
  EXPECT_EQ(after.value()->title, "a2");
  EXPECT_EQ(fetch_a, 2);
}

TEST(MetadataCacheTest, ZeroMaxEntriesIsUnlimited) {
  TestContext ctx(0);
  int fetch_a = 0;
  int fetch_b = 0;
  int fetch_c = 0;
  int unused = 0;
  auto revalidate = track_fetch("unused", "unused", unused);
  const auto key_a = make_key("lib", "a");
  const auto key_b = make_key("lib", "b");
  const auto key_c = make_key("lib", "c");

  ASSERT_TRUE(ctx.cache
                  ->get_track(key_a, make_config(1000),
                              track_fetch("a", "a", fetch_a), revalidate)
                  .ok());
  ASSERT_TRUE(ctx.cache
                  ->get_track(key_b, make_config(1000),
                              track_fetch("b", "b", fetch_b), revalidate)
                  .ok());
  ASSERT_TRUE(ctx.cache
                  ->get_track(key_c, make_config(1000),
                              track_fetch("c", "c", fetch_c), revalidate)
                  .ok());

  ASSERT_TRUE(ctx.cache
                  ->get_track(key_a, make_config(1000),
                              track_fetch("a", "a", fetch_a), revalidate)
                  .ok());
  ASSERT_TRUE(ctx.cache
                  ->get_track(key_b, make_config(1000),
                              track_fetch("b", "b", fetch_b), revalidate)
                  .ok());
  ASSERT_TRUE(ctx.cache
                  ->get_track(key_c, make_config(1000),
                              track_fetch("c", "c", fetch_c), revalidate)
                  .ok());

  EXPECT_EQ(fetch_a, 1);
  EXPECT_EQ(fetch_b, 1);
  EXPECT_EQ(fetch_c, 1);
  EXPECT_EQ(unused, 0);
}

TEST(MetadataCacheTest, NullPoolReturnsNull) {
  EXPECT_EQ(media_library::make_metadata_cache(nullptr), nullptr);
}

TEST(MetadataCacheTest, BatchFetchFillsMissesAndPreservesDuplicates) {
  TestContext ctx;
  const std::vector<media_library::MetadataCacheKey> keys = {
      make_key("lib", "a"), make_key("lib", "b"), make_key("lib", "a")};

  int fetch_calls = 0;
  std::size_t first_batch_size = 0;
  auto batch_fetch = [&](const std::vector<media_library::MetadataCacheKey> &req)
      -> media_library::Result<std::vector<media_library::TrackBatchItem>> {
    ++fetch_calls;
    if (fetch_calls == 1) {
      first_batch_size = req.size();
    }
    std::vector<media_library::TrackBatchItem> items;
    for (const auto &key : req) {
      items.push_back(media_library::TrackBatchItem::success(
          make_track(key.id, "title-" + key.id)));
    }
    return media_library::Result<std::vector<media_library::TrackBatchItem>>::
        success(std::move(items));
  };
  auto batch_revalidate =
      [](const std::vector<media_library::MetadataCacheKey> &,
         musicd::RequestCancel &)
      -> media_library::Result<std::vector<media_library::TrackBatchItem>> {
    return media_library::Result<std::vector<media_library::TrackBatchItem>>::
        success({});
  };

  auto first = ctx.cache->get_tracks(keys, make_config(1000), batch_fetch,
                                     batch_revalidate);
  ASSERT_TRUE(first.ok()) << first.error().message;
  ASSERT_EQ(first.value().size(), 3u);
  EXPECT_EQ(fetch_calls, 1);
  EXPECT_EQ(first_batch_size, 2u);
  EXPECT_EQ(first.value()[0].value().title, "title-a");
  EXPECT_EQ(first.value()[1].value().title, "title-b");
  EXPECT_EQ(first.value()[2].value().title, "title-a");
  EXPECT_EQ(first.value()[2].value().ref.entity_id, "a");

  auto second = ctx.cache->get_tracks(keys, make_config(1000), batch_fetch,
                                      batch_revalidate);
  ASSERT_TRUE(second.ok()) << second.error().message;
  ASSERT_EQ(second.value().size(), 3u);
  EXPECT_EQ(fetch_calls, 1);
  EXPECT_EQ(second.value()[0].value().title, "title-a");
  EXPECT_EQ(second.value()[2].value().title, "title-a");
}

TEST(MetadataCacheTest, BatchStaleReturnsOldAndValidatesOnce) {
  TestContext ctx;
  const std::vector<media_library::MetadataCacheKey> keys = {
      make_key("lib", "a"), make_key("lib", "b")};

  auto old_fetch = [](const std::vector<media_library::MetadataCacheKey> &req)
      -> media_library::Result<std::vector<media_library::TrackBatchItem>> {
    std::vector<media_library::TrackBatchItem> items;
    for (const auto &key : req) {
      items.push_back(media_library::TrackBatchItem::success(
          make_track(key.id, key.id + "-old")));
    }
    return media_library::Result<std::vector<media_library::TrackBatchItem>>::
        success(std::move(items));
  };
  auto ignore_revalidate =
      [](const std::vector<media_library::MetadataCacheKey> &,
         musicd::RequestCancel &)
      -> media_library::Result<std::vector<media_library::TrackBatchItem>> {
    return media_library::Result<std::vector<media_library::TrackBatchItem>>::
        success({});
  };

  auto initial = ctx.cache->get_tracks(keys, make_config(1000), old_fetch,
                                       ignore_revalidate);
  ASSERT_TRUE(initial.ok()) << initial.error().message;
  ctx.advance(1000);

  int fetch_calls = 0;
  int revalidate_calls = 0;
  std::size_t revalidate_batch_size = 0;
  auto failing_fetch =
      [&](const std::vector<media_library::MetadataCacheKey> &)
      -> media_library::Result<std::vector<media_library::TrackBatchItem>> {
    ++fetch_calls;
    return media_library::Result<std::vector<media_library::TrackBatchItem>>::
        failure(media_library::Error::make(media_library::ErrorCode::Internal,
                                           "must not fetch"));
  };
  auto batch_revalidate =
      [&](const std::vector<media_library::MetadataCacheKey> &req,
          musicd::RequestCancel &)
      -> media_library::Result<std::vector<media_library::TrackBatchItem>> {
    ++revalidate_calls;
    revalidate_batch_size = req.size();
    std::vector<media_library::TrackBatchItem> items;
    for (const auto &key : req) {
      items.push_back(media_library::TrackBatchItem::success(
          make_track(key.id, key.id + "-new")));
    }
    return media_library::Result<std::vector<media_library::TrackBatchItem>>::
        success(std::move(items));
  };

  auto stale = ctx.cache->get_tracks(keys, make_config(1000), failing_fetch,
                                     batch_revalidate);
  ASSERT_TRUE(stale.ok()) << stale.error().message;
  ASSERT_EQ(stale.value().size(), 2u);
  EXPECT_EQ(stale.value()[0].value().title, "a-old");
  EXPECT_EQ(stale.value()[1].value().title, "b-old");
  EXPECT_EQ(fetch_calls, 0);
  EXPECT_EQ(revalidate_calls, 0);
  ASSERT_EQ(ctx.pool->queued(), 1u);

  ASSERT_TRUE(ctx.pool->run_next());
  EXPECT_EQ(revalidate_calls, 1);
  EXPECT_EQ(revalidate_batch_size, 2u);
  EXPECT_EQ(ctx.pool->queued(), 0u);

  auto fresh = ctx.cache->get_tracks(keys, make_config(1000), failing_fetch,
                                     batch_revalidate);
  ASSERT_TRUE(fresh.ok()) << fresh.error().message;
  EXPECT_EQ(fresh.value()[0].value().title, "a-new");
  EXPECT_EQ(fresh.value()[1].value().title, "b-new");
  EXPECT_EQ(fetch_calls, 0);
}

TEST(MetadataCacheTest, BatchPartialFetchFailureKeepsOtherItems) {
  TestContext ctx;
  const std::vector<media_library::MetadataCacheKey> keys = {
      make_key("lib", "a"), make_key("lib", "b"),
      make_key("lib", "c")};

  auto batch_fetch = [](const std::vector<media_library::MetadataCacheKey> &req)
      -> media_library::Result<std::vector<media_library::TrackBatchItem>> {
    std::vector<media_library::TrackBatchItem> items;
    for (const auto &key : req) {
      if (key.id == "b") {
        items.push_back(media_library::TrackBatchItem::failure(
            media_library::Error::make(media_library::ErrorCode::NotFound,
                                       "missing b")));
      } else {
        items.push_back(media_library::TrackBatchItem::success(
            make_track(key.id, key.id + "-title")));
      }
    }
    return media_library::Result<std::vector<media_library::TrackBatchItem>>::
        success(std::move(items));
  };
  auto batch_revalidate =
      [](const std::vector<media_library::MetadataCacheKey> &,
         musicd::RequestCancel &)
      -> media_library::Result<std::vector<media_library::TrackBatchItem>> {
    return media_library::Result<std::vector<media_library::TrackBatchItem>>::
        success({});
  };

  auto result = ctx.cache->get_tracks(keys, make_config(1000), batch_fetch,
                                      batch_revalidate);
  ASSERT_TRUE(result.ok()) << result.error().message;
  ASSERT_EQ(result.value().size(), 3u);
  EXPECT_TRUE(result.value()[0].ok());
  ASSERT_FALSE(result.value()[1].ok());
  EXPECT_EQ(result.value()[1].error().code, media_library::ErrorCode::NotFound);
  EXPECT_TRUE(result.value()[2].ok());
  EXPECT_EQ(result.value()[2].value().title, "c-title");
}

TEST(MetadataCacheTest, BatchFetchOverallFailureMarksMissesOnly) {
  TestContext ctx;
  const std::vector<media_library::MetadataCacheKey> keys = {
      make_key("lib", "a"), make_key("lib", "b")};

  auto batch_fetch = [](const std::vector<media_library::MetadataCacheKey> &)
      -> media_library::Result<std::vector<media_library::TrackBatchItem>> {
    return media_library::Result<std::vector<media_library::TrackBatchItem>>::
        failure(media_library::Error::make(
            media_library::ErrorCode::ProviderUnavailable, "upstream down"));
  };
  auto batch_revalidate =
      [](const std::vector<media_library::MetadataCacheKey> &,
         musicd::RequestCancel &)
      -> media_library::Result<std::vector<media_library::TrackBatchItem>> {
    return media_library::Result<std::vector<media_library::TrackBatchItem>>::
        success({});
  };

  auto result = ctx.cache->get_tracks(keys, make_config(1000), batch_fetch,
                                      batch_revalidate);
  ASSERT_TRUE(result.ok()) << result.error().message;
  ASSERT_EQ(result.value().size(), 2u);
  for (const auto &item : result.value()) {
    ASSERT_FALSE(item.ok());
    EXPECT_EQ(item.error().code,
              media_library::ErrorCode::ProviderUnavailable);
    EXPECT_EQ(item.error().message, "upstream down");
  }
}

TEST(MetadataCacheTest, BatchDisabledConfigBypassesCacheAndRevalidate) {
  TestContext ctx;
  const std::vector<media_library::MetadataCacheKey> keys = {
      make_key("lib", "a"), make_key("lib", "a")};

  int fetch_calls = 0;
  int revalidate_calls = 0;
  auto batch_fetch =
      [&](const std::vector<media_library::MetadataCacheKey> &req)
      -> media_library::Result<std::vector<media_library::TrackBatchItem>> {
    ++fetch_calls;
    std::vector<media_library::TrackBatchItem> items;
    for (const auto &key : req) {
      items.push_back(media_library::TrackBatchItem::success(
          make_track(key.id, key.id + "-bypass")));
    }
    return media_library::Result<std::vector<media_library::TrackBatchItem>>::
        success(std::move(items));
  };
  auto batch_revalidate =
      [&](const std::vector<media_library::MetadataCacheKey> &,
          musicd::RequestCancel &)
      -> media_library::Result<std::vector<media_library::TrackBatchItem>> {
    ++revalidate_calls;
    return media_library::Result<std::vector<media_library::TrackBatchItem>>::
        success({});
  };

  for (int round = 0; round < 2; ++round) {
    auto result = ctx.cache->get_tracks(keys, make_config(1000, false),
                                        batch_fetch, batch_revalidate);
    ASSERT_TRUE(result.ok()) << result.error().message;
    ASSERT_EQ(result.value().size(), 2u);
    EXPECT_EQ(result.value()[0].value().title, "a-bypass");
    EXPECT_EQ(result.value()[1].value().title, "a-bypass");
  }
  EXPECT_EQ(fetch_calls, 2);
  EXPECT_EQ(revalidate_calls, 0);
  EXPECT_EQ(ctx.pool->queued(), 0u);
}

TEST(MetadataCacheTest, BatchPartialRevalidateKeepsFailedKeysOld) {
  TestContext ctx;
  const std::vector<media_library::MetadataCacheKey> keys = {
      make_key("lib", "a"), make_key("lib", "b")};

  auto old_fetch = [](const std::vector<media_library::MetadataCacheKey> &req)
      -> media_library::Result<std::vector<media_library::TrackBatchItem>> {
    std::vector<media_library::TrackBatchItem> items;
    for (const auto &key : req) {
      items.push_back(media_library::TrackBatchItem::success(
          make_track(key.id, key.id + "-old")));
    }
    return media_library::Result<std::vector<media_library::TrackBatchItem>>::
        success(std::move(items));
  };
  auto ignore_revalidate =
      [](const std::vector<media_library::MetadataCacheKey> &,
         musicd::RequestCancel &)
      -> media_library::Result<std::vector<media_library::TrackBatchItem>> {
    return media_library::Result<std::vector<media_library::TrackBatchItem>>::
        success({});
  };

  auto initial = ctx.cache->get_tracks(keys, make_config(1000), old_fetch,
                                       ignore_revalidate);
  ASSERT_TRUE(initial.ok()) << initial.error().message;
  ctx.advance(1000);

  auto batch_revalidate =
      [](const std::vector<media_library::MetadataCacheKey> &req,
         musicd::RequestCancel &)
      -> media_library::Result<std::vector<media_library::TrackBatchItem>> {
    std::vector<media_library::TrackBatchItem> items;
    for (const auto &key : req) {
      if (key.id == "b") {
        items.push_back(media_library::TrackBatchItem::failure(
            media_library::Error::make(media_library::ErrorCode::Timeout,
                                       "refresh timeout")));
      } else {
        items.push_back(media_library::TrackBatchItem::success(
            make_track(key.id, key.id + "-new")));
      }
    }
    return media_library::Result<std::vector<media_library::TrackBatchItem>>::
        success(std::move(items));
  };
  auto failing_fetch =
      [](const std::vector<media_library::MetadataCacheKey> &)
      -> media_library::Result<std::vector<media_library::TrackBatchItem>> {
    return media_library::Result<std::vector<media_library::TrackBatchItem>>::
        failure(media_library::Error::make(media_library::ErrorCode::Internal,
                                           "must not fetch"));
  };

  auto stale = ctx.cache->get_tracks(keys, make_config(1000), failing_fetch,
                                     batch_revalidate);
  ASSERT_TRUE(stale.ok()) << stale.error().message;
  ASSERT_EQ(ctx.pool->queued(), 1u);
  ASSERT_TRUE(ctx.pool->run_next());

  auto after = ctx.cache->get_tracks(keys, make_config(1000), failing_fetch,
                                     batch_revalidate);
  ASSERT_TRUE(after.ok()) << after.error().message;
  EXPECT_EQ(after.value()[0].value().title, "a-new");
  EXPECT_EQ(after.value()[1].value().title, "b-old");
}

TEST(MetadataCacheTest, BatchCancelledRevalidateKeepsOldValues) {
  TestContext ctx;
  const std::vector<media_library::MetadataCacheKey> keys = {
      make_key("lib", "a")};

  auto old_fetch = [](const std::vector<media_library::MetadataCacheKey> &req)
      -> media_library::Result<std::vector<media_library::TrackBatchItem>> {
    std::vector<media_library::TrackBatchItem> items;
    for (const auto &key : req) {
      items.push_back(media_library::TrackBatchItem::success(
          make_track(key.id, key.id + "-old")));
    }
    return media_library::Result<std::vector<media_library::TrackBatchItem>>::
        success(std::move(items));
  };
  auto ignore_revalidate =
      [](const std::vector<media_library::MetadataCacheKey> &,
         musicd::RequestCancel &)
      -> media_library::Result<std::vector<media_library::TrackBatchItem>> {
    return media_library::Result<std::vector<media_library::TrackBatchItem>>::
        success({});
  };
  auto initial = ctx.cache->get_tracks(keys, make_config(1000), old_fetch,
                                       ignore_revalidate);
  ASSERT_TRUE(initial.ok()) << initial.error().message;
  ctx.advance(1000);

  int revalidate_calls = 0;
  auto batch_revalidate =
      [&](const std::vector<media_library::MetadataCacheKey> &req,
          musicd::RequestCancel &)
      -> media_library::Result<std::vector<media_library::TrackBatchItem>> {
    ++revalidate_calls;
    std::vector<media_library::TrackBatchItem> items;
    for (const auto &key : req) {
      items.push_back(media_library::TrackBatchItem::success(
          make_track(key.id, key.id + "-new")));
    }
    return media_library::Result<std::vector<media_library::TrackBatchItem>>::
        success(std::move(items));
  };

  auto stale = ctx.cache->get_tracks(keys, make_config(1000), old_fetch,
                                     batch_revalidate);
  ASSERT_TRUE(stale.ok()) << stale.error().message;
  ASSERT_TRUE(ctx.pool->run_next_cancelled());
  EXPECT_EQ(revalidate_calls, 0);

  auto after = ctx.cache->get_tracks(keys, make_config(1000), old_fetch,
                                     batch_revalidate);
  ASSERT_TRUE(after.ok()) << after.error().message;
  EXPECT_EQ(after.value()[0].value().title, "a-old");
}

TEST(MetadataCacheTest, BatchEmptyKeysDoesNotCallCallbacks) {
  TestContext ctx;
  auto result = ctx.cache->get_tracks({}, make_config(1000), {}, {});
  ASSERT_TRUE(result.ok()) << result.error().message;
  EXPECT_TRUE(result.value().empty());
  EXPECT_EQ(ctx.pool->queued(), 0u);
}

} // namespace
