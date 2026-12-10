// 可选的真实上游测试：默认跳过，只有 MUSICD_NETEASE_LIVE=1 时才连网。
//
// test/unit 的其余用例都保证离线；这里保留同一个二进制但用 GTEST_SKIP
// 明确划出边界：
//   * 默认 ctest 全离线，不会因为外网/凭据缺失而失败；
//   * 显式开启后直接打 config.json 里配置的网易云 API，验证
//     NeteaseLibrary 的元数据、封面流与图片缓存命中。
//
// 配置来源（按优先级）：
//   MUSICD_NETEASE_CONFIG 指定的文件；
//   从当前目录向上最多 8 层找到的 config.json（ctest 在 build/ 下运行）。
//
// 可用环境变量覆盖实体 id：
//   MUSICD_NETEASE_ALBUM_ID      默认 32311
//   MUSICD_NETEASE_PLAYLIST_ID   默认 3778678

#include "providers/netease/api/client.h"
#include "providers/netease/api/transport.h"
#include "cache/cache_library.h"
#include "media/domain.h"
#include "media/library.h"
#include "providers/netease/netease_library.h"
#include "media/stream_resolve.h"

#include <gtest/gtest.h>
#include <json/json.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr const char *kLiveEnv = "MUSICD_NETEASE_LIVE";

struct LiveConfig {
  std::string api_base{"http://127.0.0.1:3000"};
  std::string uid;
  std::string cookie;
  std::string real_ip;
  std::string default_level{"exhigh"};
  int timeout_ms = 8000;
  int metadata_ttl_ms = 600000;
  int max_concurrency = 4;
  int min_request_interval_ms = 0;
};

std::string env_or(const char *name, const char *fallback) {
  const char *raw = std::getenv(name);
  return raw != nullptr && *raw != '\0' ? raw : fallback;
}

std::string json_string_or(const Json::Value &object, const char *key,
                           const std::string &fallback) {
  if (!object.isMember(key)) {
    return fallback;
  }
  const Json::Value &value = object[key];
  if (value.isString()) {
    return value.asString();
  }
  if (value.isInt64()) {
    return std::to_string(value.asInt64());
  }
  return fallback;
}

int json_int_or(const Json::Value &object, const char *key, int fallback) {
  if (!object.isMember(key) || !object[key].isInt64()) {
    return fallback;
  }
  return static_cast<int>(object[key].asInt64());
}

std::optional<fs::path> find_config(std::string &error) {
  if (const char *raw = std::getenv("MUSICD_NETEASE_CONFIG");
      raw != nullptr && *raw != '\0') {
    const fs::path path(raw);
    if (fs::exists(path)) {
      return path;
    }
    error = "MUSICD_NETEASE_CONFIG 指向的文件不存在: " + path.string();
    return std::nullopt;
  }

  std::error_code ec;
  fs::path dir = fs::current_path(ec);
  for (int depth = 0; depth < 8 && !dir.empty(); ++depth) {
    const fs::path candidate = dir / "config.json";
    if (fs::exists(candidate)) {
      return candidate;
    }
    const fs::path parent = dir.parent_path();
    if (parent == dir) {
      break;
    }
    dir = parent;
  }
  error = "向上 8 层内找不到 config.json（可用 MUSICD_NETEASE_CONFIG 指定）";
  return std::nullopt;
}

std::optional<LiveConfig> load_config(const fs::path &path,
                                      std::string &error) {
  std::ifstream in(path);
  if (!in) {
    error = "无法打开 " + path.string();
    return std::nullopt;
  }
  Json::CharReaderBuilder builder;
  Json::Value root;
  std::string parse_error;
  if (!Json::parseFromStream(builder, in, &root, &parse_error)) {
    error = "解析 " + path.string() + " 失败: " + parse_error;
    return std::nullopt;
  }
  if (!root.isObject() || !root["libraries"].isArray()) {
    error = path.string() + " 缺少 libraries 数组";
    return std::nullopt;
  }

  for (const Json::Value &library : root["libraries"]) {
    if (!library.isObject() || json_string_or(library, "type", {}) != "netease") {
      continue;
    }
    if (library.isMember("enabled") && !library["enabled"].asBool()) {
      continue;
    }
    LiveConfig config;
    config.api_base =
        json_string_or(library, "api_base", config.api_base);
    config.uid = json_string_or(library, "uid", {});
    config.cookie = json_string_or(library, "cookie", {});
    config.real_ip = json_string_or(library, "real_ip", {});
    config.default_level =
        json_string_or(library, "default_level", config.default_level);
    config.timeout_ms = json_int_or(library, "timeout_ms", config.timeout_ms);
    config.metadata_ttl_ms =
        json_int_or(library, "metadata_ttl_ms", config.metadata_ttl_ms);
    config.max_concurrency =
        json_int_or(library, "max_concurrency", config.max_concurrency);
    config.min_request_interval_ms = json_int_or(
        library, "min_request_interval_ms", config.min_request_interval_ms);
    return config;
  }

  error = path.string() + " 里没有启用的 netease 库";
  return std::nullopt;
}

// 统计真正打到 transport 的请求数；NeteaseClient 的 TTL 命中不会增加。
class CountingTransport final : public api_enhanced::NeteaseTransport {
public:
  explicit CountingTransport(
      std::shared_ptr<api_enhanced::NeteaseTransport> inner)
      : inner_(std::move(inner)) {}

  media_library::Result<std::string>
  get(const std::string &path,
      const std::vector<std::pair<std::string, std::string>> &query,
      const media_library::CallContext &ctx) override {
    {
      std::lock_guard<std::mutex> lock(mu_);
      ++counts_[path];
    }
    return inner_->get(path, query, ctx);
  }

  int count(const std::string &path) const {
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = counts_.find(path);
    return it == counts_.end() ? 0 : it->second;
  }

private:
  std::shared_ptr<api_enhanced::NeteaseTransport> inner_;
  mutable std::mutex mu_;
  std::map<std::string, int> counts_;
};

media_library::Result<std::string>
read_all(musicd::io::IByteReader &stream) {
  std::string out;
  std::vector<std::byte> buffer(1 << 16);
  for (;;) {
    auto chunk =
        stream.read(musicd::io::ByteSpan(buffer.data(), buffer.size()));
    if (!chunk.ok()) {
      return media_library::Result<std::string>::failure(
          musicd::io::to_error(chunk.error()));
    }
    if (chunk.value() == 0) {
      return media_library::Result<std::string>::success(std::move(out));
    }
    out.append(reinterpret_cast<const char *>(buffer.data()), chunk.value());
  }
}

class NeteaseLiveTest : public ::testing::Test {
protected:
  void SetUp() override {
    const char *enabled = std::getenv(kLiveEnv);
    if (enabled == nullptr || std::string(enabled) != "1") {
      GTEST_SKIP() << "设置 " << kLiveEnv
                   << "=1 才访问真实网易云 API（默认保持离线）";
    }

    std::string error;
    const auto config_path = find_config(error);
    if (!config_path.has_value()) {
      FAIL() << error;
      return;
    }
    const auto config = load_config(*config_path, error);
    if (!config.has_value()) {
      FAIL() << error;
      return;
    }

    cache_dir_ = fs::temp_directory_path() /
                 ("musicd_netease_live_" + std::to_string(::getpid()) + "_" +
                  std::to_string(++counter_));
    std::error_code ec;
    fs::remove_all(cache_dir_, ec);

    media_library::CacheLibraryOptions cache_options;
    cache_options.directory = cache_dir_;
    // 本测试只走同步路径，后台再验证线程会引入时序噪声。
    cache_options.revalidate_workers = 0;
    cache_options.gc_interval_seconds = 0;
    cache_ = std::make_shared<media_library::CacheLibrary>(cache_options);
    ASSERT_TRUE(cache_->init(error)) << error;

    api_enhanced::NeteaseTransportOptions transport_options;
    transport_options.api_base = config->api_base;
    transport_options.cookie = config->cookie;
    transport_options.timeout_ms = config->timeout_ms;
    transport_options.max_concurrency = config->max_concurrency;
    transport_options.min_request_interval_ms =
        config->min_request_interval_ms;
    transport_options.real_ip = config->real_ip;

    api_enhanced::NeteaseClientOptions client_options;
    client_options.cookie = config->cookie;
    client_options.real_ip = config->real_ip;
    client_options.default_level = config->default_level;
    client_options.metadata_ttl_ms = config->metadata_ttl_ms;

    auto http = api_enhanced::make_http_transport(transport_options);
    ASSERT_NE(http, nullptr) << "api_base 不是合法 URL: " << config->api_base;
    auto throttled = api_enhanced::make_throttled_transport(
        std::move(http), transport_options.max_concurrency,
        transport_options.min_request_interval_ms);
    counting_ = std::make_shared<CountingTransport>(std::move(throttled));
    client_ = std::make_shared<api_enhanced::NeteaseClient>(counting_,
                                                           client_options);
    library_ = std::make_shared<media_library::NeteaseLibrary>(
        "netease-main", "网易云音乐", client_, config->uid, cache_);
    library_->initialize();
  }

  void TearDown() override {
    library_.reset();
    client_.reset();
    counting_.reset();
    cache_.reset();
    if (!cache_dir_.empty()) {
      std::error_code ec;
      fs::remove_all(cache_dir_, ec);
    }
  }

  static std::atomic<int> counter_;
  fs::path cache_dir_;
  std::shared_ptr<media_library::CacheLibrary> cache_;
  std::shared_ptr<CountingTransport> counting_;
  std::shared_ptr<api_enhanced::NeteaseClient> client_;
  std::shared_ptr<media_library::NeteaseLibrary> library_;
};

std::atomic<int> NeteaseLiveTest::counter_{0};

media_library::SourceRef album_ref(const std::string &id) {
  return media_library::SourceRef{"netease-main",
                                  media_library::EntityType::Album, id};
}

media_library::SourceRef playlist_ref(const std::string &id) {
  return media_library::SourceRef{"netease-main",
                                  media_library::EntityType::Playlist, id};
}

} // namespace

TEST_F(NeteaseLiveTest, AlbumMetadataAndArtworkCache) {
  const std::string album_id = env_or("MUSICD_NETEASE_ALBUM_ID", "32311");
  const media_library::CallContext ctx;

  const auto album = library_->get_album(album_ref(album_id), ctx);
  ASSERT_TRUE(album.ok()) << album.error().message;
  EXPECT_FALSE(album.value().title.empty());

  media_library::ArtworkRef artwork;
  artwork.owner = album_ref(album_id);

  auto first =
      library_->artwork_location(artwork,
                                 media_library::StreamIntent::MetadataOnly, ctx);
  ASSERT_TRUE(first.ok()) << first.error().message;
  EXPECT_EQ(first.value().stream, nullptr);

  first = library_->artwork_location(artwork,
                                     media_library::StreamIntent::OpenStream,
                                     ctx);
  ASSERT_TRUE(first.ok()) << first.error().message;
  ASSERT_NE(first.value().stream, nullptr);
  auto first_bytes = read_all(*first.value().stream);
  ASSERT_TRUE(first_bytes.ok()) << first_bytes.error().message;
  EXPECT_FALSE(first_bytes.value().empty());

  // 第二次必须命中图片缓存：不再请求 /album，字节一致。
  const int requests_after_miss = counting_->count("/album");
  auto second = library_->artwork_location(
      artwork, media_library::StreamIntent::OpenStream, ctx);
  ASSERT_TRUE(second.ok()) << second.error().message;
  ASSERT_NE(second.value().stream, nullptr);
  auto second_bytes = read_all(*second.value().stream);
  ASSERT_TRUE(second_bytes.ok()) << second_bytes.error().message;
  EXPECT_EQ(second_bytes.value(), first_bytes.value());
  EXPECT_EQ(counting_->count("/album"), requests_after_miss);

  // 缓存写完后 MetadataOnly 应带校验值（上游给 Content-MD5 或 Last-Modified）。
  const auto cached = library_->artwork_location(
      artwork, media_library::StreamIntent::MetadataOnly, ctx);
  ASSERT_TRUE(cached.ok()) << cached.error().message;
  EXPECT_TRUE(cached.value().metadata.etag.has_value());
  EXPECT_GE(cache_->stats().entries, 1u);
}

TEST_F(NeteaseLiveTest, PlaylistArtworkCache) {
  const std::string playlist_id =
      env_or("MUSICD_NETEASE_PLAYLIST_ID", "3778678");
  const media_library::CallContext ctx;

  media_library::ArtworkRef artwork;
  artwork.owner = playlist_ref(playlist_id);

  auto first =
      library_->artwork_location(artwork,
                                 media_library::StreamIntent::MetadataOnly, ctx);
  ASSERT_TRUE(first.ok()) << first.error().message;
  EXPECT_EQ(first.value().stream, nullptr);

  first = library_->artwork_location(artwork,
                                     media_library::StreamIntent::OpenStream,
                                     ctx);
  ASSERT_TRUE(first.ok()) << first.error().message;
  ASSERT_NE(first.value().stream, nullptr);
  auto first_bytes = read_all(*first.value().stream);
  ASSERT_TRUE(first_bytes.ok()) << first_bytes.error().message;
  EXPECT_FALSE(first_bytes.value().empty());

  const int requests_after_miss = counting_->count("/playlist/detail");
  auto second = library_->artwork_location(
      artwork, media_library::StreamIntent::OpenStream, ctx);
  ASSERT_TRUE(second.ok()) << second.error().message;
  ASSERT_NE(second.value().stream, nullptr);
  auto second_bytes = read_all(*second.value().stream);
  ASSERT_TRUE(second_bytes.ok()) << second_bytes.error().message;
  EXPECT_EQ(second_bytes.value(), first_bytes.value());
  EXPECT_EQ(counting_->count("/playlist/detail"), requests_after_miss);

  const auto cached = library_->artwork_location(
      artwork, media_library::StreamIntent::MetadataOnly, ctx);
  ASSERT_TRUE(cached.ok()) << cached.error().message;
  EXPECT_TRUE(cached.value().metadata.etag.has_value());
}

TEST_F(NeteaseLiveTest, SizedArtworkIsSeparateCacheEntry) {
  const std::string album_id = env_or("MUSICD_NETEASE_ALBUM_ID", "32311");
  const media_library::CallContext ctx;

  media_library::ArtworkRef artwork;
  artwork.owner = album_ref(album_id);
  artwork.width = 500;
  artwork.height = 500;

  auto first = library_->artwork_location(
      artwork, media_library::StreamIntent::OpenStream, ctx);
  ASSERT_TRUE(first.ok()) << first.error().message;
  ASSERT_NE(first.value().stream, nullptr);
  auto first_bytes = read_all(*first.value().stream);
  ASSERT_TRUE(first_bytes.ok()) << first_bytes.error().message;
  EXPECT_FALSE(first_bytes.value().empty());

  auto second = library_->artwork_location(
      artwork, media_library::StreamIntent::OpenStream, ctx);
  ASSERT_TRUE(second.ok()) << second.error().message;
  ASSERT_NE(second.value().stream, nullptr);
  auto second_bytes = read_all(*second.value().stream);
  ASSERT_TRUE(second_bytes.ok()) << second_bytes.error().message;
  EXPECT_EQ(second_bytes.value(), first_bytes.value());

  EXPECT_GE(cache_->stats().entries, 1u);
}