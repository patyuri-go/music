// 网易云客户端 cookie 白名单与 Set-Cookie 回写测试。

#include <gtest/gtest.h>

#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "core/config_store.h"
#include "core/error.h"
#include "providers/netease/api/client.h"
#include "providers/netease/api/transport.h"

namespace {

using api_enhanced::NeteaseClient;
using api_enhanced::NeteaseClientOptions;
using api_enhanced::NeteaseResponse;
using api_enhanced::NeteaseTransport;

class RecordingTransport final : public NeteaseTransport {
public:
  media_library::Result<NeteaseResponse>
  get(const std::string &path,
      const std::vector<std::pair<std::string, std::string>> &query,
      const media_library::CallContext &) override {
    last_path = path;
    last_query = query;
    if (!ok) {
      return media_library::Result<NeteaseResponse>::failure(
          media_library::Error::make(media_library::ErrorCode::ProviderUnavailable,
                                     "transport failed"));
    }
    return media_library::Result<NeteaseResponse>::success(
        NeteaseResponse{body, set_cookie});
  }

  bool ok{true};
  std::string body{"{}"};
  std::vector<std::string> set_cookie;
  std::string last_path;
  std::vector<std::pair<std::string, std::string>> last_query;
};

class FakeConfig final : public config::INeteaseConfig {
public:
  media_library::Result<config::NeteaseConfig> get() const override {
    if (!available) {
      return media_library::Result<config::NeteaseConfig>::failure(
          media_library::Error::make(media_library::ErrorCode::NotFound,
                                     "no netease"));
    }
    return media_library::Result<config::NeteaseConfig>::success(current);
  }

  media_library::Result<bool>
  update(std::function<void(config::NeteaseConfig &)> mutate) override {
    mutate(current);
    return media_library::Result<bool>::success(update_changed);
  }

  musicd::Status save() const override {
    ++saves;
    return musicd::Status::success();
  }

  bool available{true};
  bool update_changed{true};
  config::NeteaseConfig current;
  mutable int saves{0};
};

bool has_pair(const std::vector<std::pair<std::string, std::string>> &query,
              const std::string &name, const std::string &value) {
  for (const auto &pair : query) {
    if (pair.first == name && pair.second == value) {
      return true;
    }
  }
  return false;
}

bool has_key(const std::vector<std::pair<std::string, std::string>> &query,
             const std::string &name) {
  for (const auto &pair : query) {
    if (pair.first == name) {
      return true;
    }
  }
  return false;
}

NeteaseClientOptions options(std::shared_ptr<FakeConfig> config) {
  NeteaseClientOptions out;
  out.cookie = "FALLBACK=1";
  out.netease_config = std::move(config);
  return out;
}

TEST(NeteaseCookieTest, CookieOnlyOnWhitelistedPaths) {
  auto transport = std::make_shared<RecordingTransport>();
  auto config = std::make_shared<FakeConfig>();
  config->current.cookie = "MUSIC_U=abc";
  auto client = NeteaseClient(transport, options(config));

  transport->body = R"({"data":{"account":{"id":1}}})";
  ASSERT_TRUE(client.login_status(media_library::CallContext{}).ok());
  EXPECT_EQ(transport->last_path, "/login/status");
  EXPECT_TRUE(has_pair(transport->last_query, "cookie", "MUSIC_U=abc"));

  transport->body = R"({"songs":[]})";
  ASSERT_TRUE(client.song_detail({1}, media_library::CallContext{}).ok());
  EXPECT_EQ(transport->last_path, "/song/detail");
  EXPECT_FALSE(has_key(transport->last_query, "cookie"));

  transport->body =
      R"({"data":[{"id":1,"url":"http://example/x.mp3","code":200}]})";
  ASSERT_TRUE(client.song_url(1, "exhigh", media_library::CallContext{}).ok());
  EXPECT_EQ(transport->last_path, "/song/url/v1");
  EXPECT_TRUE(has_pair(transport->last_query, "cookie", "MUSIC_U=abc"));

  transport->body = R"({"result":{"songs":[]}})";
  ASSERT_TRUE(client.search_songs("x", 10, 0, media_library::CallContext{}).ok());
  EXPECT_EQ(transport->last_path, "/cloudsearch");
  EXPECT_TRUE(has_pair(transport->last_query, "cookie", "MUSIC_U=abc"));
}

TEST(NeteaseCookieTest, FallsBackToOptionsCookieWhenConfigUnavailable) {
  auto transport = std::make_shared<RecordingTransport>();
  auto config = std::make_shared<FakeConfig>();
  config->available = false;
  auto client = NeteaseClient(transport, options(config));

  transport->body = R"({"data":{}})";
  ASSERT_TRUE(client.login_status(media_library::CallContext{}).ok());
  EXPECT_TRUE(has_pair(transport->last_query, "cookie", "FALLBACK=1"));
}

TEST(NeteaseCookieTest, MergesSetCookieAndSavesOnlyWhenChanged) {
  auto transport = std::make_shared<RecordingTransport>();
  auto config = std::make_shared<FakeConfig>();
  config->current.cookie = "A=1";
  auto client = NeteaseClient(transport, options(config));

  transport->body = R"({"data":{}})";
  transport->set_cookie = {"MUSIC_U=abc; Path=/; Max-Age=3600",
                           "__csrf=xyz", "A=; Max-Age=0"};
  ASSERT_TRUE(client.login_status(media_library::CallContext{}).ok());
  EXPECT_EQ(config->current.cookie, "MUSIC_U=abc; __csrf=xyz");
  EXPECT_EQ(config->saves, 1);

  transport->set_cookie.clear();
  ASSERT_TRUE(client.login_status(media_library::CallContext{}).ok());
  EXPECT_EQ(config->saves, 1);
}

TEST(NeteaseCookieTest, SetCookieOnOtherPathIsIgnored) {
  auto transport = std::make_shared<RecordingTransport>();
  auto config = std::make_shared<FakeConfig>();
  config->current.cookie = "A=1";
  auto client = NeteaseClient(transport, options(config));

  transport->body = R"({"songs":[]})";
  transport->set_cookie = {"MUSIC_U=abc"};
  ASSERT_TRUE(client.song_detail({1}, media_library::CallContext{}).ok());
  EXPECT_EQ(config->current.cookie, "A=1");
  EXPECT_EQ(config->saves, 0);
}

TEST(NeteaseCookieTest, UnchangedUpdateDoesNotSave) {
  auto transport = std::make_shared<RecordingTransport>();
  auto config = std::make_shared<FakeConfig>();
  config->current.cookie = "A=1";
  config->update_changed = false;
  auto client = NeteaseClient(transport, options(config));

  transport->body = R"({"data":{}})";
  transport->set_cookie = {"A=2"};
  ASSERT_TRUE(client.login_status(media_library::CallContext{}).ok());
  EXPECT_EQ(config->saves, 0);
}

} // namespace
