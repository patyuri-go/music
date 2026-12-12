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
                               std::move(display_name), enabled, 0,
                               std::move(options)};
}

config::LibraryConfig make_netease(std::string display_name = "网易云音乐",
                                   bool enabled = true, int priority = 0) {
  config::NeteaseConfig options;
  options.id = "netease-main";
  options.enabled = enabled;
  options.max_concurrency = 6;
  options.timeout_ms = 1234;
  options.options_json = R"({"type":"netease","id":"netease-main"})";
  return config::LibraryConfig{std::string("netease"),
                               std::string("netease-main"),
                               std::move(display_name), enabled, priority,
                               std::move(options)};
}

} // namespace

TEST(MediaRuntimeOptionsTest, ConvertsLibrariesAndPriority) {
  const config::LibrariesConfig libraries = {make_local(), make_netease()};
  const std::vector<config::LibraryPriorityConfig> priority = {
      {"metadata", {"local-main", "netease-main"}},
      {"search", {"netease-main"}}};

  auto built = media_library::build_media_runtime_options(
      libraries, priority, media_library::CacheLibraryOptions{});
  ASSERT_TRUE(built.ok());

  const media_library::MediaRuntimeOptions &options = built.value();
  ASSERT_EQ(options.libraries.size(), 2u);
  EXPECT_EQ(options.libraries[0].spec.library_id, "local-main");
  EXPECT_EQ(options.libraries[0].spec.display_name, "本地音乐");
  EXPECT_EQ(options.libraries[0].spec.platform,
            media_library::PlatformKind::Local);
  EXPECT_EQ(options.libraries[0].spec.priority, 100);

  EXPECT_EQ(options.libraries[1].spec.library_id, "netease-main");
  EXPECT_EQ(options.libraries[1].spec.platform,
            media_library::PlatformKind::NetEase);
  EXPECT_EQ(options.libraries[1].spec.priority, 50);
  EXPECT_EQ(options.libraries[1].limits.max_concurrency, 6);
  EXPECT_EQ(options.libraries[1].limits.default_timeout_ms, 1234);

  ASSERT_EQ(options.orders.size(), 2u);
  EXPECT_EQ(options.orders[0].aspect, "metadata");
  EXPECT_EQ(options.orders[0].library_ids,
            std::vector<std::string>({"local-main", "netease-main"}));
  EXPECT_EQ(options.orders[1].aspect, "search");
  EXPECT_EQ(options.orders[1].library_ids,
            std::vector<std::string>({"netease-main"}));
}

TEST(MediaRuntimeOptionsTest, SkipsDisabledLibrariesAndFiltersPriority) {
  const config::LibrariesConfig libraries = {
      make_local(), make_netease("网易云音乐", /*enabled=*/false)};
  const std::vector<config::LibraryPriorityConfig> priority = {
      {"metadata", {"netease-main", "local-main"}}};

  auto built = media_library::build_media_runtime_options(
      libraries, priority, media_library::CacheLibraryOptions{});
  ASSERT_TRUE(built.ok());

  const media_library::MediaRuntimeOptions &options = built.value();
  ASSERT_EQ(options.libraries.size(), 1u);
  EXPECT_EQ(options.libraries[0].spec.library_id, "local-main");
  ASSERT_EQ(options.orders.size(), 1u);
  EXPECT_EQ(options.orders[0].library_ids,
            std::vector<std::string>({"local-main"}));
}

TEST(MediaRuntimeOptionsTest, ExplicitPriorityOverridesPlatformDefault) {
  const config::LibrariesConfig libraries = {
      make_local(), make_netease("网易云音乐", true, /*priority=*/7)};

  auto built = media_library::build_media_runtime_options(
      libraries, {}, media_library::CacheLibraryOptions{});
  ASSERT_TRUE(built.ok());
  ASSERT_EQ(built.value().libraries.size(), 2u);
  EXPECT_EQ(built.value().libraries[1].spec.priority, 7);
}

TEST(MediaRuntimeOptionsTest, RejectsMissingDisplayName) {
  const config::LibrariesConfig libraries = {make_local("local-main", "")};

  auto built = media_library::build_media_runtime_options(
      libraries, {}, media_library::CacheLibraryOptions{});
  ASSERT_FALSE(built.ok());
  EXPECT_EQ(built.error().code, musicd::ErrorCode::InvalidRequest);
}

TEST(MediaRuntimeOptionsTest, RejectsWrongEnabledNeteaseId) {
  config::LibraryConfig netease = make_netease();
  netease.id = "netease-2";
  std::get<config::NeteaseConfig>(netease.options).id = "netease-2";
  const config::LibrariesConfig libraries = {make_local(), netease};

  auto built = media_library::build_media_runtime_options(
      libraries, {}, media_library::CacheLibraryOptions{});
  ASSERT_FALSE(built.ok());
  EXPECT_EQ(built.error().code, musicd::ErrorCode::InvalidRequest);
}

TEST(MediaRuntimeOptionsTest, RejectsNoEnabledLibrary) {
  const config::LibrariesConfig libraries = {
      make_local("local-main", "本地音乐", false),
      make_netease("网易云音乐", false)};

  auto built = media_library::build_media_runtime_options(
      libraries, {}, media_library::CacheLibraryOptions{});
  ASSERT_FALSE(built.ok());
  EXPECT_EQ(built.error().code, musicd::ErrorCode::InvalidRequest);
}

TEST(MediaRuntimeOptionsTest, RejectsMissingLocalLibrary) {
  const config::LibrariesConfig libraries = {make_netease()};

  auto built = media_library::build_media_runtime_options(
      libraries, {}, media_library::CacheLibraryOptions{});
  ASSERT_FALSE(built.ok());
  EXPECT_EQ(built.error().code, musicd::ErrorCode::InvalidRequest);
}
