// 网易云 Cookie 解析/合并的纯函数测试。
//
// 这里钉住三条边界：请求侧 cookie 的值可以包含 '='；Set-Cookie 只取
// 第一段 name=value；合并按 key 原位替换、删除和追加，保留未触碰顺序。

#include <gtest/gtest.h>

#include "providers/netease/api/cookie.h"

namespace {

TEST(CookieTest, ParsesPairsAndKeepsEqualsInValue) {
  const auto pairs = api_enhanced::parse_cookie(
      " MUSIC_U=abc==; __csrf=xyz ; broken ; empty= ; =bad");
  ASSERT_EQ(pairs.size(), 3u);
  EXPECT_EQ(pairs[0].first, "MUSIC_U");
  EXPECT_EQ(pairs[0].second, "abc==");
  EXPECT_EQ(pairs[1].first, "__csrf");
  EXPECT_EQ(pairs[1].second, "xyz");
  EXPECT_EQ(pairs[2].first, "empty");
  EXPECT_EQ(pairs[2].second, "");
}

TEST(CookieTest, ParsesSetCookieAndDetectsDeletion) {
  std::string name;
  std::string value;
  bool remove = false;

  ASSERT_TRUE(api_enhanced::parse_set_cookie(
      "MUSIC_U=abc==; Path=/; Max-Age=3600", name, value, remove));
  EXPECT_EQ(name, "MUSIC_U");
  EXPECT_EQ(value, "abc==");
  EXPECT_FALSE(remove);

  ASSERT_TRUE(api_enhanced::parse_set_cookie(
      "MUSIC_U=deleted; Max-Age=0; Path=/", name, value, remove));
  EXPECT_EQ(name, "MUSIC_U");
  EXPECT_TRUE(remove);

  ASSERT_TRUE(api_enhanced::parse_set_cookie(
      "MUSIC_U=deleted; Max-Age=-1", name, value, remove));
  EXPECT_TRUE(remove);

  ASSERT_TRUE(api_enhanced::parse_set_cookie(
      "MUSIC_U=; Expires=Thu, 01 Jan 1970 00:00:00 GMT", name, value, remove));
  EXPECT_TRUE(remove);

  EXPECT_FALSE(api_enhanced::parse_set_cookie("broken", name, value, remove));
}

TEST(CookieTest, MergeReplacesDeletesAndAppendsPreservingOrder) {
  const std::string current = "A=1; B=2; C=3";
  const std::string merged = api_enhanced::merge_cookie(
      current, {"B=20; Max-Age=3600", "D=4", "C=; Max-Age=0"});
  EXPECT_EQ(merged, "A=1; B=20; D=4");
}

TEST(CookieTest, MergeIntoEmptyCookie) {
  EXPECT_EQ(api_enhanced::merge_cookie(
                "", {"MUSIC_U=u; Path=/", "__csrf=c"}),
            "MUSIC_U=u; __csrf=c");
}

} // namespace
