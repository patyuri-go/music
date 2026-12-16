// 目录回调压力测试：五个方法各 10000 次并行执行。
//
// 这是手动运行的独立可执行文件，不注册到 CTest。每个方法一个线程，
// 每次目录调用在脚本内发起两个 HTTP 请求（先创建句柄再依次 await）。

#include "test_support.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using plugin_catalog_test::CatalogFixture;
using plugin_catalog_test::kHttpBody;
using plugin_catalog_test::kLibraryId;
using plugin_catalog_test::make_context;

constexpr int kIterationsPerMethod = 10000;
constexpr int kMethodCount = 5;
constexpr int kTotalCalls = kIterationsPerMethod * kMethodCount;
constexpr std::uint64_t kTotalRequests = static_cast<std::uint64_t>(kTotalCalls) * 2;

const std::string kHttpPair = std::string(kHttpBody) + "+" + kHttpBody;

struct FailureState {
  void fail(int method, int iteration, const std::string &message) {
    std::lock_guard<std::mutex> lock(mutex);
    if (first_failure.empty()) {
      first_failure = "方法 " + std::to_string(method) + " 第 " +
                      std::to_string(iteration) + " 次调用失败: " + message;
    }
    stop.store(true, std::memory_order_release);
  }

  bool stopped() const { return stop.load(std::memory_order_acquire); }

  std::mutex mutex;
  std::string first_failure;
  std::atomic<bool> stop{false};
};

bool expect(bool condition, const std::string &message, std::string &error) {
  if (condition) {
    return true;
  }
  error = message;
  return false;
}

bool run_tracks(media_library::CatalogReader &reader, int iteration,
                std::string &error) {
  const std::string id = "track-" + std::to_string(iteration);
  const media_library::TrackRef ref{kLibraryId,
                                    media_library::EntityType::Track, id};
  auto batch = reader.get_tracks({ref}, make_context());
  if (!batch.ok()) {
    error = "get_tracks 返回错误: " + batch.error().message;
    return false;
  }
  if (!expect(batch.value().size() == 1, "get_tracks 返回项数不对", error)) {
    return false;
  }
  if (!batch.value()[0].ok()) {
    error = "get_tracks 批量项返回错误: " +
            batch.value()[0].error().message;
    return false;
  }
  const auto &track = batch.value()[0].value();
  if (!expect(track.ref == ref, "get_tracks 返回 ref 不匹配", error) ||
      !expect(track.title == "track:" + id + ":" + kHttpPair,
              "get_tracks title 不匹配: " + track.title, error) ||
      !expect(track.duration_ms.has_value() && *track.duration_ms == 4200,
              "get_tracks duration_ms 不匹配", error) ||
      !expect(track.playable, "get_tracks playable 应为 true", error) ||
      !expect(track.genres.size() == 1 && track.genres[0] == "test-genre",
              "get_tracks genres 不匹配", error) ||
      !expect(track.artists.size() == 1 &&
                  track.artists[0].name == "Artist " + id &&
                  track.artists[0].ref.entity_id == "a-" + id,
              "get_tracks artists 不匹配", error) ||
      !expect(track.album.has_value() && track.album->title == "Album 1" &&
                  track.album->ref.entity_id == "album-1",
              "get_tracks album 不匹配", error)) {
    return false;
  }
  return true;
}

bool run_album(media_library::CatalogReader &reader, int iteration,
               std::string &error) {
  const std::string id = "album-" + std::to_string(iteration);
  const media_library::AlbumRef ref{kLibraryId,
                                    media_library::EntityType::Album, id};
  auto result = reader.get_album(ref, make_context());
  if (!result.ok()) {
    error = "get_album 返回错误: " + result.error().message;
    return false;
  }
  const auto &album = result.value();
  if (!expect(album.ref == ref, "get_album 返回 ref 不匹配", error) ||
      !expect(album.title == "album:" + id + ":" + kHttpPair,
              "get_album title 不匹配: " + album.title, error) ||
      !expect(album.year.has_value() && *album.year == 2024,
              "get_album year 不匹配", error) ||
      !expect(album.artists.size() == 1 &&
                  album.artists[0].ref.entity_id == "aa-" + id &&
                  album.artists[0].name == "Album Artist",
              "get_album artists 不匹配", error)) {
    return false;
  }
  return true;
}

bool run_artist(media_library::CatalogReader &reader, int iteration,
                std::string &error) {
  const std::string id = "artist-" + std::to_string(iteration);
  const media_library::ArtistRef ref{kLibraryId,
                                     media_library::EntityType::Artist, id};
  auto result = reader.get_artist(ref, make_context());
  if (!result.ok()) {
    error = "get_artist 返回错误: " + result.error().message;
    return false;
  }
  const auto &artist = result.value();
  if (!expect(artist.ref == ref, "get_artist 返回 ref 不匹配", error) ||
      !expect(artist.name == "artist:" + id + ":" + kHttpPair,
              "get_artist name 不匹配: " + artist.name, error) ||
      !expect(artist.sort_name == "sorted-" + id,
              "get_artist sort_name 不匹配: " + artist.sort_name, error)) {
    return false;
  }
  return true;
}

bool run_album_tracks(media_library::CatalogReader &reader, int iteration,
                      std::string &error) {
  const std::string id = "album-lt-" + std::to_string(iteration);
  const media_library::AlbumRef ref{kLibraryId,
                                    media_library::EntityType::Album, id};
  media_library::PageRequest page;
  page.limit = 25;
  page.offset = iteration;
  auto result = reader.list_album_tracks(ref, page, make_context());
  if (!result.ok()) {
    error = "list_album_tracks 返回错误: " + result.error().message;
    return false;
  }
  const auto &result_page = result.value();
  if (!expect(result_page.items.size() == 1,
              "list_album_tracks items 数量不对", error) ||
      !expect(result_page.items[0].ref.entity_id == "track-from-" + id,
              "list_album_tracks item ref 不匹配", error) ||
      !expect(result_page.items[0].title ==
                  "album-tracks:-:25:" + std::to_string(iteration) + ":" +
                      kHttpPair,
              "list_album_tracks title 不匹配: " +
                  result_page.items[0].title,
              error) ||
      !expect(result_page.items[0].playable,
              "list_album_tracks playable 应为 true", error) ||
      !expect(result_page.next_cursor.has_value() &&
                  *result_page.next_cursor == "cursor-next",
              "list_album_tracks next_cursor 不匹配", error) ||
      !expect(result_page.has_more,
              "list_album_tracks has_more 应为 true", error)) {
    return false;
  }
  return true;
}

bool run_artist_albums(media_library::CatalogReader &reader, int iteration,
                       std::string &error) {
  const std::string id = "artist-la-" + std::to_string(iteration);
  const media_library::ArtistRef ref{kLibraryId,
                                     media_library::EntityType::Artist, id};
  media_library::PageRequest page;
  page.limit = 30;
  page.offset = iteration;
  auto result = reader.list_artist_albums(ref, page, make_context());
  if (!result.ok()) {
    error = "list_artist_albums 返回错误: " + result.error().message;
    return false;
  }
  const auto &result_page = result.value();
  if (!expect(result_page.items.size() == 1,
              "list_artist_albums items 数量不对", error) ||
      !expect(result_page.items[0].ref.entity_id == "album-from-" + id,
              "list_artist_albums item ref 不匹配", error) ||
      !expect(result_page.items[0].title ==
                  "artist-albums:-:30:" + std::to_string(iteration) + ":" +
                      kHttpPair,
              "list_artist_albums title 不匹配: " +
                  result_page.items[0].title,
              error) ||
      !expect(result_page.next_cursor.has_value() &&
                  *result_page.next_cursor == "albums-next",
              "list_artist_albums next_cursor 不匹配", error) ||
      !expect(result_page.has_more,
              "list_artist_albums has_more 应为 true", error)) {
    return false;
  }
  return true;
}

using Worker = bool (*)(media_library::CatalogReader &, int, std::string &);

constexpr Worker kWorkers[kMethodCount] = {
    run_tracks,       run_album, run_artist,
    run_album_tracks, run_artist_albums,
};

} // namespace

int main() {
  CatalogFixture fixture;
  std::string error;
  if (!fixture.start(error)) {
    std::cerr << "启动目录插件失败: " << error << "\n";
    return 1;
  }
  auto &reader = fixture.reader();

  FailureState failure;
  std::atomic<int> ready{0};
  std::atomic<bool> go{false};
  std::atomic<int> completed{0};
  std::vector<std::thread> threads;
  threads.reserve(kMethodCount);

  for (int method = 0; method < kMethodCount; ++method) {
    threads.emplace_back([&, method]() {
      ready.fetch_add(1, std::memory_order_acq_rel);
      while (!go.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      const Worker worker = kWorkers[method];
      for (int iteration = 0; iteration < kIterationsPerMethod; ++iteration) {
        if (failure.stopped()) {
          return;
        }
        std::string call_error;
        if (!worker(reader, iteration, call_error)) {
          failure.fail(method, iteration, call_error);
          return;
        }
        completed.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }

  while (ready.load(std::memory_order_acquire) < kMethodCount) {
    std::this_thread::yield();
  }
  const auto started = std::chrono::steady_clock::now();
  go.store(true, std::memory_order_release);
  for (auto &thread : threads) {
    thread.join();
  }
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - started);

  if (failure.stopped()) {
    std::cerr << failure.first_failure << "\n";
    fixture.host().close();
    return 1;
  }

  const int done_calls = completed.load(std::memory_order_relaxed);
  const std::uint64_t request_count = fixture.request_count();
  const bool calls_ok = done_calls == kTotalCalls;
  const bool requests_ok = request_count == kTotalRequests;

  const double elapsed_ms = static_cast<double>(elapsed.count());
  const double seconds = elapsed_ms / 1000.0;
  const double qps = seconds > 0.0 ? static_cast<double>(done_calls) / seconds
                                   : 0.0;
  const double average_ms =
      done_calls > 0 ? elapsed_ms / static_cast<double>(done_calls) : 0.0;

  std::cout << "catalog calls: " << done_calls << "/" << kTotalCalls << "\n"
            << "http requests: " << request_count << "/" << kTotalRequests
            << "\n"
            << "elapsed ms: " << elapsed.count() << "\n"
            << "avg ms/call: " << average_ms << "\n"
            << "QPS: " << qps << "\n";

  fixture.host().close();
  const bool registry_empty = fixture.registry().list().empty();
  const bool requests_unchanged = fixture.request_count() == kTotalRequests;

  if (!calls_ok || !requests_ok || !registry_empty || !requests_unchanged) {
    if (!calls_ok) {
      std::cerr << "目录调用总数不匹配\n";
    }
    if (!requests_ok) {
      std::cerr << "HTTP 请求总数不匹配\n";
    }
    if (!registry_empty) {
      std::cerr << "关闭后媒体库注册未清空\n";
    }
    if (!requests_unchanged) {
      std::cerr << "关闭后仍有 HTTP 请求执行\n";
    }
    return 1;
  }

  std::cout << "stress passed\n";
  return 0;
}
