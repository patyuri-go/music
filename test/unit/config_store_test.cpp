// 配置存储的语义测试。
//
// 钉住这些边界：
//   - initial.libraries 为空或三节非法时拒绝构造；
//   - 五个接口共享同一份快照，apply 成功后新快照可见、旧快照不变；
//   - 节级 apply 只改自己那一节；
//   - libraries 删除库时自动清理优先级里的悬空引用；
//   - 并发 snapshot / apply 不产生空快照。

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "core/config_store.h"

namespace {

config::LibraryConfig make_local(std::string id = "local-main",
                                 std::string display_name = "本地音乐") {
  config::LocalLibraryConfig options;
  options.id = id;
  return config::LibraryConfig{std::string("local"), std::move(id),
                               std::move(display_name), true,
                               std::move(options)};
}

config::LibraryConfig make_netease(std::string id = "netease-main",
                                   std::string display_name = "网易云音乐",
                                   bool enabled = true) {
  config::NeteaseConfig options;
  options.id = id;
  options.enabled = enabled;
  return config::LibraryConfig{std::string("netease"), std::move(id),
                               std::move(display_name), enabled,
                               std::move(options)};
}

config::Config base_config() {
  config::Config config;
  config.libraries = {make_local()};
  return config;
}

config::Config two_library_config() {
  config::Config config = base_config();
  config.libraries.push_back(make_netease());
  config.library_priority = {
      {"metadata", {{"local-main", 10}, {"netease-main", 20}}}};
  return config;
}

} // namespace

TEST(ConfigStoreTest, EmptyLibrariesRejected) {
  EXPECT_THROW(config::make_config_store(config::Config{}),
               std::invalid_argument);
}

TEST(ConfigStoreTest, MissingDisplayNameRejected) {
  config::Config config = base_config();
  config.libraries[0].display_name.clear();
  EXPECT_THROW(config::make_config_store(config), std::invalid_argument);
}

TEST(ConfigStoreTest, ReaderSharesInitialSnapshot) {
  auto store = config::make_config_store(base_config());
  auto snapshot = store.reader->snapshot();

  ASSERT_NE(snapshot, nullptr);
  ASSERT_EQ(snapshot->libraries.size(), 1u);
  EXPECT_EQ(snapshot->libraries[0].id, "local-main");
  EXPECT_EQ(snapshot->libraries[0].display_name, "本地音乐");
}

TEST(ConfigStoreTest, PlaylistApplyIsAtomicAndKeepsOldSnapshots) {
  auto store = config::make_config_store(base_config());
  auto before = store.reader->snapshot();

  config::PlaylistCacheConfig next;
  next.playlist_ttl = std::chrono::milliseconds{1500};
  next.track_ttl = std::chrono::milliseconds{2500};
  next.workers = 3;
  next.queue_capacity = 64;

  ASSERT_TRUE(store.playlist->apply(next).ok());

  auto after = store.reader->snapshot();
  EXPECT_EQ(after->playlist_cache.playlist_ttl.count(), 1500);
  EXPECT_EQ(after->playlist_cache.track_ttl.count(), 2500);
  EXPECT_EQ(after->playlist_cache.workers, 3u);
  EXPECT_EQ(after->playlist_cache.queue_capacity, 64u);

  EXPECT_EQ(before->playlist_cache.playlist_ttl.count(), 3000);
  EXPECT_EQ(before->playlist_cache.workers, 2u);
  EXPECT_EQ(store.playlist->playlist_cache().track_ttl.count(), 2500);
}

TEST(ConfigStoreTest, InvalidPlaylistConfigDoesNotChangeStore) {
  auto store = config::make_config_store(base_config());
  auto before = store.reader->snapshot();

  config::PlaylistCacheConfig invalid;
  invalid.workers = 0;

  auto status = store.playlist->apply(invalid);
  ASSERT_FALSE(status.ok());
  EXPECT_EQ(status.error().code, musicd::ErrorCode::InvalidRequest);
  EXPECT_EQ(store.reader->snapshot(), before);
  EXPECT_EQ(store.playlist->playlist_cache().workers, 2u);
}

TEST(ConfigStoreTest, LibrariesApplyPrunesPriority) {
  auto store = config::make_config_store(two_library_config());

  config::LibrariesConfig next = {make_local("local-main")};
  ASSERT_TRUE(store.libraries->apply(next).ok());

  auto snapshot = store.reader->snapshot();
  ASSERT_EQ(snapshot->libraries.size(), 1u);
  EXPECT_EQ(snapshot->libraries[0].id, "local-main");
  ASSERT_EQ(snapshot->library_priority.size(), 1u);
  ASSERT_EQ(snapshot->library_priority.at("metadata").size(), 1u);
  EXPECT_EQ(snapshot->library_priority.at("metadata").at("local-main"), 10);
}

TEST(ConfigStoreTest, PriorityRejectsUnknownLibrary) {
  auto store = config::make_config_store(two_library_config());

  config::LibraryPriorityMap next = {{"stream", {{"missing", 5}}}};
  auto status = store.priority->apply(next);

  ASSERT_FALSE(status.ok());
  EXPECT_EQ(status.error().code, musicd::ErrorCode::InvalidRequest);
  ASSERT_EQ(store.priority->library_priority().size(), 1u);
  ASSERT_EQ(store.priority->library_priority().at("metadata").size(), 2u);
}

TEST(ConfigStoreTest, PriorityRejectsUnknownAspectAndOutOfRange) {
  auto store = config::make_config_store(two_library_config());

  auto status = store.priority->apply({{"bogus", {{"local-main", 1}}}});
  ASSERT_FALSE(status.ok());
  EXPECT_EQ(status.error().code, musicd::ErrorCode::InvalidRequest);

  status = store.priority->apply({{"metadata", {{"local-main", -1}}}});
  ASSERT_FALSE(status.ok());
  EXPECT_EQ(status.error().code, musicd::ErrorCode::InvalidRequest);

  status = store.priority->apply(
      {{"metadata", {{"local-main", config::kMaxLibraryPriority + 1}}}});
  ASSERT_FALSE(status.ok());
  EXPECT_EQ(status.error().code, musicd::ErrorCode::InvalidRequest);
}

TEST(ConfigStoreTest, PriorityApplyReplacesOnlyPriority) {
  auto store = config::make_config_store(two_library_config());
  auto before = store.reader->snapshot();

  config::LibraryPriorityMap next = {{"stream", {{"netease-main", 30}}}};
  ASSERT_TRUE(store.priority->apply(next).ok());

  auto after = store.reader->snapshot();
  ASSERT_EQ(after->library_priority.size(), 1u);
  ASSERT_EQ(after->library_priority.count("stream"), 1u);
  EXPECT_EQ(after->library_priority.at("stream").at("netease-main"), 30);
  EXPECT_EQ(after->libraries.size(), 2u);
  ASSERT_EQ(before->library_priority.count("metadata"), 1u);
}

TEST(ConfigStoreTest, ObserverReceivesSuccessfulApplyOnly) {
  std::vector<config::LibraryPriorityMap> observed;
  auto store = config::make_config_store(
      two_library_config(), nullptr,
      [&observed](const config::Config &next) {
        observed.push_back(next.library_priority);
      });

  ASSERT_TRUE(store.priority
                  ->apply({{"search", {{"local-main", 7}}}})
                  .ok());
  ASSERT_EQ(observed.size(), 1u);
  EXPECT_EQ(observed[0].at("search").at("local-main"), 7);

  ASSERT_FALSE(store.priority
                   ->apply({{"search", {{"ghost", 1}}}})
                   .ok());
  EXPECT_EQ(observed.size(), 1u);
}

TEST(ConfigStoreTest, WholeConfigApplyReplacesSectionsAndKeepsOldSnapshot) {
  auto store = config::make_config_store(base_config());
  auto before = store.reader->snapshot();

  config::Config next = base_config();
  next.port = 1234;
  next.libraries[0].display_name = "本地音乐 2";
  next.library_priority = {{"search", {{"local-main", 3}}}};
  next.playlist_cache.track_ttl = std::chrono::milliseconds{42};

  ASSERT_TRUE(store.writer->apply(std::move(next)).ok());

  auto after = store.reader->snapshot();
  EXPECT_EQ(after->port, 1234);
  ASSERT_EQ(after->libraries.size(), 1u);
  EXPECT_EQ(after->libraries[0].display_name, "本地音乐 2");
  ASSERT_EQ(after->library_priority.size(), 1u);
  ASSERT_EQ(after->library_priority.count("search"), 1u);
  EXPECT_EQ(after->library_priority.at("search").at("local-main"), 3);
  EXPECT_EQ(after->playlist_cache.track_ttl.count(), 42);

  EXPECT_EQ(before->libraries[0].display_name, "本地音乐");
  EXPECT_EQ(before->playlist_cache.track_ttl.count(), 3000);
}

TEST(ConfigStoreTest, InvalidWholeConfigIsRejectedAtomically) {
  auto store = config::make_config_store(base_config());
  auto before = store.reader->snapshot();

  config::Config next = base_config();
  next.library_priority = {{"metadata", {{"ghost", 1}}}};

  auto status = store.writer->apply(std::move(next));
  ASSERT_FALSE(status.ok());
  EXPECT_EQ(status.error().code, musicd::ErrorCode::InvalidRequest);
  EXPECT_EQ(store.reader->snapshot(), before);
}

TEST(ConfigStoreTest, ConcurrentSnapshotAndApply) {
  auto store = config::make_config_store(base_config());

  std::atomic<bool> failed{false};
  std::vector<std::thread> readers;
  for (int i = 0; i < 4; ++i) {
    readers.emplace_back([&store, &failed] {
      for (int j = 0; j < 500; ++j) {
        auto snapshot = store.reader->snapshot();
        if (snapshot == nullptr || snapshot->libraries.empty()) {
          failed = true;
        }
      }
    });
  }

  for (int i = 0; i < 200; ++i) {
    config::PlaylistCacheConfig next;
    next.playlist_ttl = std::chrono::milliseconds{i};
    if (!store.playlist->apply(next).ok()) {
      failed = true;
    }
  }

  for (auto &reader : readers) {
    reader.join();
  }
  EXPECT_FALSE(failed.load());
}

namespace {

class RecordingPersister final : public config::IConfigPersister {
public:
  musicd::Status save(std::shared_ptr<const config::Config> config) override {
    ++calls;
    last = std::move(config);
    return musicd::Status::success();
  }

  int calls = 0;
  std::shared_ptr<const config::Config> last;
};

} // namespace

TEST(NeteaseConfigTest, GetTargetsEnabledLibrary) {
  auto store = config::make_config_store(two_library_config());

  auto result = store.netease->get();
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(result.value().id, "netease-main");
  EXPECT_TRUE(result.value().enabled);
  EXPECT_NE(result.value().options_json.find("\"type\":\"netease\""),
            std::string::npos);
}

TEST(NeteaseConfigTest, GetAndSaveReturnNotFoundWithoutEnabledLibrary) {
  auto store = config::make_config_store(base_config());

  auto got = store.netease->get();
  ASSERT_FALSE(got.ok());
  EXPECT_EQ(got.error().code, musicd::ErrorCode::NotFound);

  auto saved = store.netease->save();
  ASSERT_FALSE(saved.ok());
  EXPECT_EQ(saved.error().code, musicd::ErrorCode::NotFound);
}

TEST(NeteaseConfigTest, SaveWithoutPersisterIsUnsupported) {
  auto store = config::make_config_store(two_library_config());
  auto saved = store.netease->save();
  ASSERT_FALSE(saved.ok());
  EXPECT_EQ(saved.error().code, musicd::ErrorCode::Unsupported);
}

TEST(NeteaseConfigTest, UpdateChangesCookieAndRegeneratesOptionsJson) {
  auto persister = std::make_shared<RecordingPersister>();
  auto store = config::make_config_store(two_library_config(), persister);

  auto changed = store.netease->update(
      [](config::NeteaseConfig &config) { config.cookie = "MUSIC_U=abc"; });
  ASSERT_TRUE(changed.ok());
  EXPECT_TRUE(changed.value());
  EXPECT_EQ(store.netease->get().value().cookie, "MUSIC_U=abc");
  EXPECT_NE(store.netease->get().value().options_json.find(
                "\"cookie\":\"MUSIC_U=abc\""),
            std::string::npos);

  ASSERT_TRUE(store.netease->save().ok());
  ASSERT_EQ(persister->calls, 1);
  ASSERT_NE(persister->last, nullptr);
  const auto &snapshot = *persister->last;
  ASSERT_EQ(snapshot.libraries.size(), 2u);
  const auto &netease = std::get<config::NeteaseConfig>(
      snapshot.libraries[1].options);
  EXPECT_EQ(netease.cookie, "MUSIC_U=abc");
  EXPECT_NE(netease.options_json.find("\"cookie\":\"MUSIC_U=abc\""),
            std::string::npos);
}

TEST(NeteaseConfigTest, UpdateWithoutChangeReturnsFalseAndDoesNotSave) {
  auto persister = std::make_shared<RecordingPersister>();
  auto store = config::make_config_store(two_library_config(), persister);

  auto changed = store.netease->update([](config::NeteaseConfig &) {});
  ASSERT_TRUE(changed.ok());
  EXPECT_FALSE(changed.value());
  EXPECT_EQ(persister->calls, 0);
}

TEST(NeteaseConfigTest, UpdateRejectsIdentityChanges) {
  auto store = config::make_config_store(two_library_config());

  auto changed = store.netease->update(
      [](config::NeteaseConfig &config) { config.id = "other"; });
  ASSERT_FALSE(changed.ok());
  EXPECT_EQ(changed.error().code, musicd::ErrorCode::InvalidRequest);

  changed = store.netease->update(
      [](config::NeteaseConfig &config) { config.enabled = false; });
  ASSERT_FALSE(changed.ok());
  EXPECT_EQ(changed.error().code, musicd::ErrorCode::InvalidRequest);
  EXPECT_TRUE(store.netease->get().value().enabled);
}
