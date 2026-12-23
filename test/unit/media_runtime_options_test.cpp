// build_media_runtime_options 的纯转换测试。
//
// 只钉住配置到运行期装配参数的映射，不创建库实例、不初始化 MediaRuntime。

#include <gtest/gtest.h>

#include <string>
#include <utility>
#include <vector>

#include "runtime/media_runtime.h"

namespace {

config::LibraryConfig make_local(std::string id = "local-main",
                                 std::string display_name = "本地音乐",
                                 bool enabled = true) {
  config::LocalLibraryConfig options;
  options.id = id;
  options.options_json = R"({"type":"local","id":"local-main"})";
  return config::LibraryConfig{std::string("local"), std::move(id),
                               std::move(display_name), enabled,
                               std::move(options)};
}

config::LibraryConfig make_unknown() {
  config::LocalLibraryConfig options;
  options.id = "legacy-main";
  return config::LibraryConfig{std::string("legacy"),
                               std::string("legacy-main"),
                               std::string("Legacy"), true,
                               std::move(options)};
}

} // namespace

TEST(MediaRuntimeOptionsTest, ConvertsLibrariesWithoutPriority) {
  const config::LibrariesConfig libraries = {make_local()};

  auto built = media_library::build_media_runtime_options(
      libraries, media_library::CacheLibraryOptions{});
  ASSERT_TRUE(built.ok());

  const media_library::MediaRuntimeOptions &options = built.value();
  ASSERT_EQ(options.libraries.size(), 1u);
  EXPECT_EQ(options.libraries[0].spec.library_id, "local-main");
  EXPECT_EQ(options.libraries[0].spec.display_name, "本地音乐");
  EXPECT_EQ(options.libraries[0].spec.platform,
            media_library::PlatformKind::Local);
  EXPECT_TRUE(options.priorities == nullptr);
}

TEST(MediaRuntimeOptionsTest, IgnoresUnknownLibraryTypes) {
  const config::LibrariesConfig libraries = {make_local(), make_unknown()};

  auto built = media_library::build_media_runtime_options(
      libraries, media_library::CacheLibraryOptions{});
  ASSERT_TRUE(built.ok());

  const media_library::MediaRuntimeOptions &options = built.value();
  ASSERT_EQ(options.libraries.size(), 1u);
  EXPECT_EQ(options.libraries[0].spec.library_id, "local-main");
}

TEST(MediaRuntimeOptionsTest, RejectsMissingDisplayName) {
  const config::LibrariesConfig libraries = {make_local("local-main", "")};

  auto built = media_library::build_media_runtime_options(
      libraries, media_library::CacheLibraryOptions{});
  ASSERT_FALSE(built.ok());
  EXPECT_EQ(built.error().code, musicd::ErrorCode::InvalidRequest);
}

TEST(MediaRuntimeOptionsTest, RejectsNoEnabledLibrary) {
  const config::LibrariesConfig libraries = {
      make_local("local-main", "本地音乐", false)};

  auto built = media_library::build_media_runtime_options(
      libraries, media_library::CacheLibraryOptions{});
  ASSERT_FALSE(built.ok());
  EXPECT_EQ(built.error().code, musicd::ErrorCode::InvalidRequest);
}

TEST(MediaRuntimeOptionsTest, RejectsMissingLocalLibrary) {
  const config::LibrariesConfig libraries = {make_unknown()};

  auto built = media_library::build_media_runtime_options(
      libraries, media_library::CacheLibraryOptions{});
  ASSERT_FALSE(built.ok());
  EXPECT_EQ(built.error().code, musicd::ErrorCode::InvalidRequest);
}
