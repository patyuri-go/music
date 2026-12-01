// 网易云封面 -> CacheLibrary 接线的离线单元测试。
//
// 用 FakeNeteaseTransport 提供 /album、/playlist/detail 响应；缓存预先填充后，
// artwork_location 必须从缓存返回字节，不建立任何 HTTP 连接。歌单封面则
// 走独立出口 get_playlist_artwork：每次都问平台，不写图片缓存。

#include "api/api-enhanced/client.h"
#include "api/api-enhanced/transport.h"
#include "db.h"
#include "cache/artwork_cache.h"
#include "cache/cache_library.h"
#include "media_library/domain.h"
#include "media_library/netease/netease_library.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

namespace fs = std::filesystem;

using media_library::ArtworkRef;
using media_library::ByteStream;
using media_library::CacheLibrary;
using media_library::CacheLibraryOptions;
using media_library::EntityType;
using media_library::Result;
using media_library::SourceRef;
using media_library::Status;
using media_library::StreamInfo;

class TempCacheDir {
public:
  TempCacheDir() {
    static std::atomic<int> counter{0};
    path_ = fs::temp_directory_path() /
            ("musicd_netease_cache_test_" + std::to_string(::getpid()) + "_" +
             std::to_string(counter.fetch_add(1)));
    std::error_code ec;
    fs::remove_all(path_, ec);
    fs::create_directories(path_, ec);
  }
  ~TempCacheDir() {
    std::error_code ec;
    fs::remove_all(path_, ec);
  }
  const fs::path &path() const { return path_; }

private:
  fs::path path_;
};

class MemoryStream final : public ByteStream {
public:
  explicit MemoryStream(std::string data)
      : data_(std::move(data)) {}

  StreamInfo info() const override {
    return StreamInfo{"image/jpeg", static_cast<std::int64_t>(data_.size()),
                      true};
  }
  Status prepare() override { return Status::success(); }
  Result<std::vector<std::byte>> read(std::size_t max_bytes) override {
    const std::size_t count =
        std::min(max_bytes, data_.size() - static_cast<std::size_t>(offset_));
    std::vector<std::byte> out(count);
    if (count > 0) {
      std::memcpy(out.data(), data_.data() + offset_, count);
      offset_ += count;
    }
    return Result<std::vector<std::byte>>::success(std::move(out));
  }
  Status seek(std::int64_t offset) override {
    if (offset < 0 || static_cast<std::size_t>(offset) > data_.size()) {
      return Status::failure(media_library::Error::make(
          media_library::ErrorCode::InvalidRequest, "invalid seek"));
    }
    offset_ = static_cast<std::size_t>(offset);
    return Status::success();
  }

private:
  std::string data_;
  std::size_t offset_ = 0;
};

bool readAll(ByteStream &stream, std::string &out) {
  out.clear();
  while (true) {
    auto chunk = stream.read(4096);
    if (!chunk.ok()) {
      return false;
    }
    if (chunk.value().empty()) {
      return true;
    }
    out.append(reinterpret_cast<const char *>(chunk.value().data()),
               chunk.value().size());
  }
}

} // namespace

TEST(NeteaseArtworkCacheTest, PlaylistArtworkAlwaysHitsUpstreamAndSkipsCache) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  auto cache = std::make_shared<CacheLibrary>(options);
  std::string error;
  ASSERT_TRUE(cache->init(error)) << error;

  auto transport = std::make_shared<api_enhanced::FakeNeteaseTransport>();
  // coverImgUrl 故意指向一个不可用地址：这里只关心上游 detail 的调用次数，
  // 打开图片流失败不影响计数断言，也不会访问真实网络。
  transport->set_reply(
      "/playlist/detail",
      {true,
       R"({"playlist":{"id":3571089302,"name":"cover","coverImgUrl":"http://127.0.0.1:1/cover.jpg"}})",
       media_library::ErrorCode::Internal});
  auto client = std::make_shared<api_enhanced::NeteaseClient>(
      transport, api_enhanced::NeteaseClientOptions{});
  auto library = std::make_shared<media_library::NeteaseLibrary>(
      "netease-main", "网易云音乐", client, std::string{}, cache);

  const SourceRef owner{"netease-main", EntityType::Playlist, "3571089302"};
  const auto first = library->get_playlist_artwork(
      owner, media_library::StreamIntent::OpenStream,
      media_library::CallContext{});
  const auto second = library->get_playlist_artwork(
      owner, media_library::StreamIntent::OpenStream,
      media_library::CallContext{});
  // 歌单封面不走图片缓存：两次调用都要重新问平台。
  EXPECT_FALSE(first.ok());
  EXPECT_FALSE(second.ok());
  EXPECT_EQ(transport->request_count("/playlist/detail"), 2);

  // 也不写任何缓存条目：descriptor 查不到，统计仍为 0。
  ArtworkRef ref;
  ref.owner = owner;
  const auto descriptor = media_library::image_cache_descriptor_for(ref);
  const auto cached = cache->match(descriptor);
  ASSERT_FALSE(cached.ok());
  EXPECT_EQ(cached.error().code, media_library::ErrorCode::NotFound);
  EXPECT_EQ(cache->stats().entries, 0u);
}

TEST(NeteaseArtworkCacheTest, PlaylistArtworkMetadataOnlyDoesNotHitUpstream) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  auto cache = std::make_shared<CacheLibrary>(options);
  std::string error;
  ASSERT_TRUE(cache->init(error)) << error;

  auto transport = std::make_shared<api_enhanced::FakeNeteaseTransport>();
  transport->set_reply(
      "/playlist/detail",
      {true,
       R"({"playlist":{"id":3571089302,"name":"cover","coverImgUrl":"http://127.0.0.1:1/cover.jpg"}})",
       media_library::ErrorCode::Internal});
  auto client = std::make_shared<api_enhanced::NeteaseClient>(
      transport, api_enhanced::NeteaseClientOptions{});
  auto library = std::make_shared<media_library::NeteaseLibrary>(
      "netease-main", "网易云音乐", client, std::string{}, cache);

  const SourceRef owner{"netease-main", EntityType::Playlist, "3571089302"};
  const auto resolved = library->get_playlist_artwork(
      owner, media_library::StreamIntent::MetadataOnly,
      media_library::CallContext{});
  ASSERT_TRUE(resolved.ok()) << resolved.error().message;
  EXPECT_EQ(resolved.value().stream, nullptr);
  EXPECT_EQ(resolved.value().metadata.owner, owner);
  EXPECT_EQ(resolved.value().metadata.mime_type, "image/jpeg");
  EXPECT_EQ(resolved.value().metadata.content_length, -1);
  EXPECT_TRUE(resolved.value().metadata.range_supported);
  EXPECT_TRUE(resolved.value().metadata.cache_tag.empty());
  EXPECT_EQ(transport->request_count("/playlist/detail"), 0);
  EXPECT_EQ(cache->stats().entries, 0u);
}

TEST(NeteaseArtworkCacheTest, PlaylistArtworkDetailFailureKeepsProviderUnavailable) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  auto cache = std::make_shared<CacheLibrary>(options);
  std::string error;
  ASSERT_TRUE(cache->init(error)) << error;

  auto transport = std::make_shared<api_enhanced::FakeNeteaseTransport>();
  // detail 本身失败（网络/上游 5xx）：不能退化成「没有封面」的 NotFound。
  transport->set_reply(
      "/playlist/detail",
      {false, std::string{},
       media_library::ErrorCode::ProviderUnavailable});
  auto client = std::make_shared<api_enhanced::NeteaseClient>(
      transport, api_enhanced::NeteaseClientOptions{});
  auto library = std::make_shared<media_library::NeteaseLibrary>(
      "netease-main", "网易云音乐", client, std::string{}, cache);

  const SourceRef owner{"netease-main", EntityType::Playlist, "3571089302"};
  const auto resolved = library->get_playlist_artwork(
      owner, media_library::StreamIntent::OpenStream,
      media_library::CallContext{});
  ASSERT_FALSE(resolved.ok());
  EXPECT_EQ(resolved.error().code,
            media_library::ErrorCode::ProviderUnavailable);
  EXPECT_EQ(transport->request_count("/playlist/detail"), 1);
  EXPECT_EQ(cache->stats().entries, 0u);
}

TEST(NeteaseArtworkCacheTest, PlaylistArtworkEmptyCoverIsNotFound) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  auto cache = std::make_shared<CacheLibrary>(options);
  std::string error;
  ASSERT_TRUE(cache->init(error)) << error;

  auto transport = std::make_shared<api_enhanced::FakeNeteaseTransport>();
  // 歌单存在但没有封面：NotFound，不合成兜底图。
  transport->set_reply(
      "/playlist/detail",
      {true, R"({"playlist":{"id":3571089302,"name":"no cover"}})",
       media_library::ErrorCode::Internal});
  auto client = std::make_shared<api_enhanced::NeteaseClient>(
      transport, api_enhanced::NeteaseClientOptions{});
  auto library = std::make_shared<media_library::NeteaseLibrary>(
      "netease-main", "网易云音乐", client, std::string{}, cache);

  const SourceRef owner{"netease-main", EntityType::Playlist, "3571089302"};
  const auto resolved = library->get_playlist_artwork(
      owner, media_library::StreamIntent::OpenStream,
      media_library::CallContext{});
  ASSERT_FALSE(resolved.ok());
  EXPECT_EQ(resolved.error().code, media_library::ErrorCode::NotFound);
  EXPECT_EQ(transport->request_count("/playlist/detail"), 1);
  EXPECT_EQ(cache->stats().entries, 0u);
}

TEST(NeteaseArtworkCacheTest, PlaylistArtworkDetailNotFoundStaysNotFound) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  auto cache = std::make_shared<CacheLibrary>(options);
  std::string error;
  ASSERT_TRUE(cache->init(error)) << error;

  auto transport = std::make_shared<api_enhanced::FakeNeteaseTransport>();
  // 上游明确「歌单不存在」：必须原样是 NotFound，不能被改写成其他错误。
  transport->set_reply("/playlist/detail",
                       {false, std::string{},
                        media_library::ErrorCode::NotFound});
  auto client = std::make_shared<api_enhanced::NeteaseClient>(
      transport, api_enhanced::NeteaseClientOptions{});
  auto library = std::make_shared<media_library::NeteaseLibrary>(
      "netease-main", "网易云音乐", client, std::string{}, cache);

  const SourceRef owner{"netease-main", EntityType::Playlist, "3571089302"};
  const auto resolved = library->get_playlist_artwork(
      owner, media_library::StreamIntent::OpenStream,
      media_library::CallContext{});
  ASSERT_FALSE(resolved.ok());
  EXPECT_EQ(resolved.error().code, media_library::ErrorCode::NotFound);
  EXPECT_EQ(transport->request_count("/playlist/detail"), 1);
}

// 歌单走 artwork_location 已不再有专用分支：picture_of 对 Playlist 直接
// 返回空，自然 NotFound，绝不能误发 playlist/detail。
TEST(NeteaseArtworkCacheTest, PlaylistArtworkLocationDoesNotHitPlaylistDetail) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  auto cache = std::make_shared<CacheLibrary>(options);
  std::string error;
  ASSERT_TRUE(cache->init(error)) << error;

  auto transport = std::make_shared<api_enhanced::FakeNeteaseTransport>();
  auto client = std::make_shared<api_enhanced::NeteaseClient>(
      transport, api_enhanced::NeteaseClientOptions{});
  auto library = std::make_shared<media_library::NeteaseLibrary>(
      "netease-main", "网易云音乐", client, std::string{}, cache);

  const SourceRef owner{"netease-main", EntityType::Playlist, "3571089302"};
  ArtworkRef ref;
  ref.owner = owner;
  const auto resolved =
      library->artwork_location(ref, media_library::StreamIntent::OpenStream,
                                media_library::CallContext{});
  ASSERT_FALSE(resolved.ok());
  EXPECT_EQ(resolved.error().code, media_library::ErrorCode::NotFound);
  EXPECT_EQ(transport->request_count("/playlist/detail"), 0);
}

TEST(NeteaseArtworkCacheTest, HitServesCachedBytesWithoutSource) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  auto cache = std::make_shared<CacheLibrary>(options);
  std::string error;
  ASSERT_TRUE(cache->init(error)) << error;

  auto transport = std::make_shared<api_enhanced::FakeNeteaseTransport>();
  transport->set_reply(
      "/album",
      {true,
       R"({"album":{"id":18875,"name":"叶惠美","picUrl":"http://p1.example.test/a.jpg"}})",
       media_library::ErrorCode::Internal});
  auto client = std::make_shared<api_enhanced::NeteaseClient>(
      transport, api_enhanced::NeteaseClientOptions{});

  auto library = std::make_shared<media_library::NeteaseLibrary>(
      "netease-main", "网易云音乐", client, std::string{}, cache);

  const SourceRef owner{"netease-main", EntityType::Album, "18875"};
  auto artwork = library->get_artwork(owner, media_library::CallContext{});
  ASSERT_TRUE(artwork.ok()) << artwork.error().message;
  const ArtworkRef ref = artwork.value();
  EXPECT_TRUE(ref.cache_tag.empty());

  const auto descriptor = media_library::image_cache_descriptor_for(ref);
  const std::string payload = "cached-cover";
  auto filled = cache->open(
      descriptor,
      [payload]() -> Result<std::unique_ptr<ByteStream>> {
        return Result<std::unique_ptr<ByteStream>>::success(
            std::make_unique<MemoryStream>(payload));
      },
      "image/jpeg");
  ASSERT_TRUE(filled.ok()) << filled.error().message;
  std::string primed;
  ASSERT_TRUE(readAll(*filled.value(), primed));
  EXPECT_EQ(primed, payload);

  // 现在缓存里是该 descriptor 的条目；artwork_location 必须命中它，
  // source_factory（会访问 http://p1.example.test）绝不能被执行。
  const auto resolved =
      library->artwork_location(ref, media_library::StreamIntent::OpenStream,
                                media_library::CallContext{});
  ASSERT_TRUE(resolved.ok()) << resolved.error().message;
  ASSERT_NE(resolved.value().stream, nullptr);
  EXPECT_EQ(resolved.value().stream->local_path(), std::nullopt);
  EXPECT_EQ(resolved.value().metadata.mime_type, "image/jpeg");
  EXPECT_TRUE(resolved.value().metadata.cache_tag.empty());

  std::string content;
  ASSERT_TRUE(readAll(*resolved.value().stream, content));
  EXPECT_EQ(content, payload);
}
