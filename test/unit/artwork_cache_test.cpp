// ArtworkRef -> 缓存描述符 / 本地内容标签的纯单元测试。
// 不读 config、不连数据库、不访问网络。

#include "cache/artwork_cache.h"
#include "media_library/domain.h"
#include "media_library/source_ref.h"

#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

namespace {

namespace fs = std::filesystem;

using media_library::ArtworkRef;
using media_library::EntityType;
using media_library::SourceRef;

class TempFile {
public:
  explicit TempFile(const std::string &content) {
    static std::atomic<int> counter{0};
    path_ = fs::temp_directory_path() /
            ("musicd_artwork_cache_test_" + std::to_string(::getpid()) + "_" +
             std::to_string(counter.fetch_add(1)));
    write(content);
  }
  ~TempFile() {
    std::error_code ec;
    fs::remove(path_, ec);
  }
  TempFile(const TempFile &) = delete;
  TempFile &operator=(const TempFile &) = delete;

  void write(const std::string &content) {
    std::ofstream out(path_, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
  }
  const fs::path &path() const { return path_; }

private:
  fs::path path_;
};

} // namespace

TEST(ArtworkCacheTest, DescriptorUsesOwnerArtworkIdAndVariant) {
  const SourceRef owner{"local-main", EntityType::Album, "42"};
  const ArtworkRef ref{owner, "front", std::string("art-9"), "tag"};
  const auto desc = media_library::image_cache_descriptor_for(ref);

  EXPECT_EQ(desc.resource_id, "local-main:album:42|art-9");
  EXPECT_EQ(desc.variant, "front");
  EXPECT_EQ(desc.resource_id,
            media_library::image_cache_descriptor_for(ref).resource_id);
}

TEST(ArtworkCacheTest, DescriptorOmitsEmptyArtworkIdAndDefaultsVariant) {
  const SourceRef owner{"local-main", EntityType::Track, "7"};
  const ArtworkRef ref{owner, "", std::nullopt, ""};
  const auto desc = media_library::image_cache_descriptor_for(ref);

  EXPECT_EQ(desc.resource_id, "local-main:track:7");
  EXPECT_EQ(desc.variant, "primary");
}

TEST(ArtworkCacheTest, LocalFileTagIsOptionalAndChangesWithContent) {
  TempFile file("abc");
  const auto first = media_library::local_file_cache_tag(file.path().string());
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(first,
            media_library::local_file_cache_tag(file.path().string()));

  file.write("abcdef");
  const auto second = media_library::local_file_cache_tag(file.path().string());
  ASSERT_TRUE(second.has_value());
  EXPECT_NE(*first, *second);
}

TEST(ArtworkCacheTest, LocalFileTagRejectsMissingFile) {
  const fs::path missing =
      fs::temp_directory_path() / "musicd_artwork_cache_test_missing";
  EXPECT_FALSE(
      media_library::local_file_cache_tag(missing.string()).has_value());
}
