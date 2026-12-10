// 网易云封面 -> CacheLibrary 接线的离线单元测试。
//
// 用 FakeNeteaseTransport 提供 /album、/playlist/detail 响应；缓存预先填充后，
// artwork_location 必须从缓存返回字节，不建立任何 HTTP 连接。歌单封面与
// 专辑/单曲封面完全同路：命中阅读缓存，未命中才问平台并写回缓存。

#include "providers/netease/api/client.h"
#include "providers/netease/api/transport.h"
#include "db/db.h"
#include "cache/artwork_cache.h"
#include "cache/cache_library.h"
#include "media/domain.h"
#include "providers/netease/netease_library.h"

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
using media_library::CacheLibrary;
using media_library::CacheLibraryOptions;
using media_library::EntityType;
using media_library::Result;
using media_library::SourceRef;
using media_library::Status;
using musicd::io::ByteIoError;
using musicd::io::ByteSpan;
using musicd::io::IByteReader;
using musicd::io::ISeekableReader;
using musicd::io::IStreamMetadata;
using musicd::io::StreamInfo;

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

class MemoryStream final : public IByteReader,
                            public IStreamMetadata,
                            public ISeekableReader {
public:
  explicit MemoryStream(std::string data)
      : data_(std::move(data)) {}

  StreamInfo info() const override {
    StreamInfo info;
    info.mime_type = "image/jpeg";
    info.size_bytes = static_cast<std::int64_t>(data_.size());
    info.seekable = true;
    return info;
  }
  musicd::Status prepare() override {
    return musicd::Status::success();
  }
  Result<std::size_t, ByteIoError> read(ByteSpan buffer) override {
    const std::size_t count =
        std::min(buffer.size(), data_.size() - offset_);
    if (count > 0) {
      std::memcpy(buffer.data(), data_.data() + offset_, count);
      offset_ += count;
    }
    return Result<std::size_t, ByteIoError>::success(count);
  }
  Result<void, ByteIoError> seek(std::int64_t offset) override {
    if (offset < 0 || static_cast<std::size_t>(offset) > data_.size()) {
      return Result<void, ByteIoError>::failure(ByteIoError::InvalidArgument);
    }
    offset_ = static_cast<std::size_t>(offset);
    return Result<void, ByteIoError>::success();
  }

private:
  std::string data_;
  std::size_t offset_ = 0;
};

bool readAll(IByteReader &stream, std::string &out) {
  out.clear();
  std::vector<std::byte> buffer(4096);
  while (true) {
    auto chunk = stream.read(ByteSpan(buffer.data(), buffer.size()));
    if (!chunk.ok()) {
      return false;
    }
    if (chunk.value() == 0) {
      return true;
    }
    out.append(reinterpret_cast<const char *>(buffer.data()), chunk.value());
  }
}

} // namespace

TEST(NeteaseArtworkCacheTest, PlaylistArtworkMissHitsUpstream) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  auto cache = std::make_shared<CacheLibrary>(options);
  std::string error;
  ASSERT_TRUE(cache->init(error)) << error;

  auto transport = std::make_shared<api_enhanced::FakeNeteaseTransport>();
  // coverImgUrl 故意指向不可用地址：只关心未命中时确实问了平台，以及
  // 失败不留缓存条目；不会访问真实网络。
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
  ArtworkRef ref;
  ref.owner = owner;
  const auto resolved = library->artwork_location(
      ref, media_library::StreamIntent::OpenStream, media_library::CallContext{});
  // 取图失败会原样上报，但歌单封面确实走了平台 detail 通道。
  EXPECT_FALSE(resolved.ok());
  EXPECT_EQ(transport->request_count("/playlist/detail"), 1);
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
  ArtworkRef ref;
  ref.owner = owner;
  const auto resolved = library->artwork_location(
      ref, media_library::StreamIntent::MetadataOnly,
      media_library::CallContext{});
  ASSERT_TRUE(resolved.ok()) << resolved.error().message;
  EXPECT_EQ(resolved.value().stream, nullptr);
  EXPECT_EQ(resolved.value().metadata.owner, owner);
  EXPECT_EQ(resolved.value().metadata.mime_type, "image/jpeg");
  EXPECT_EQ(resolved.value().metadata.size_bytes, -1);
  EXPECT_TRUE(resolved.value().metadata.seekable);
  EXPECT_FALSE(resolved.value().metadata.etag.has_value());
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
  ArtworkRef ref;
  ref.owner = owner;
  const auto resolved = library->artwork_location(
      ref, media_library::StreamIntent::OpenStream, media_library::CallContext{});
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
  ArtworkRef ref;
  ref.owner = owner;
  const auto resolved = library->artwork_location(
      ref, media_library::StreamIntent::OpenStream, media_library::CallContext{});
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
  ArtworkRef ref;
  ref.owner = owner;
  const auto resolved = library->artwork_location(
      ref, media_library::StreamIntent::OpenStream, media_library::CallContext{});
  ASSERT_FALSE(resolved.ok());
  EXPECT_EQ(resolved.error().code, media_library::ErrorCode::NotFound);
  EXPECT_EQ(transport->request_count("/playlist/detail"), 1);
}

// 歌单封面与普通封面同走图片缓存：预填后命中缓存，绝不再问 platform detail。
TEST(NeteaseArtworkCacheTest, PlaylistArtworkHitServesCachedBytesWithoutSource) {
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

  const auto descriptor = media_library::image_cache_descriptor_for(ref);
  const std::string payload = "cached-playlist-cover";
  auto filled = cache->open(
      descriptor,
      [payload]() -> Result<std::unique_ptr<IByteReader>> {
        return Result<std::unique_ptr<IByteReader>>::success(
            std::make_unique<MemoryStream>(payload));
      },
      "image/jpeg");
  ASSERT_TRUE(filled.ok()) << filled.error().message;
  std::string primed;
  ASSERT_TRUE(readAll(*filled.value(), primed));
  EXPECT_EQ(primed, payload);

  const auto resolved = library->artwork_location(
      ref, media_library::StreamIntent::OpenStream, media_library::CallContext{});
  ASSERT_TRUE(resolved.ok()) << resolved.error().message;
  ASSERT_NE(resolved.value().stream, nullptr);
  EXPECT_EQ(musicd::io::as_local_path(resolved.value().stream.get()), nullptr);
  EXPECT_EQ(resolved.value().metadata.mime_type, "image/jpeg");
  EXPECT_EQ(resolved.value().metadata.size_bytes,
            static_cast<std::int64_t>(payload.size()));
  // 命中缓存后 platform detail 一次都不应该被请求。
  EXPECT_EQ(transport->request_count("/playlist/detail"), 0);
  EXPECT_EQ(cache->stats().entries, 1u);

  std::string content;
  ASSERT_TRUE(readAll(*resolved.value().stream, content));
  EXPECT_EQ(content, payload);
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

  const auto descriptor = media_library::image_cache_descriptor_for(ref);
  const std::string payload = "cached-cover";
  auto filled = cache->open(
      descriptor,
      [payload]() -> Result<std::unique_ptr<IByteReader>> {
        return Result<std::unique_ptr<IByteReader>>::success(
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
  EXPECT_EQ(musicd::io::as_local_path(resolved.value().stream.get()), nullptr);
  EXPECT_EQ(resolved.value().metadata.mime_type, "image/jpeg");
  EXPECT_FALSE(resolved.value().metadata.etag.has_value());

  std::string content;
  ASSERT_TRUE(readAll(*resolved.value().stream, content));
  EXPECT_EQ(content, payload);
}
