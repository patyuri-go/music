// 回归测试：网易云把数字字段返回成字符串时，客户端不得崩溃。
//
// 背景：field_int64() 的守卫放行 is_string，但 jsoncpp 的 asInt64() 遇到
// 字符串直接抛 "Value is not convertible to Int64."，异常穿透 parse_body
// 到 Drogon 顶层，getPlaylist 完全没有响应
// （netease-main:playlist:5246228300）。
//
// 这里用 FakeNeteaseTransport 注入平台原始 JSON，走完
// get_json -> parse_body -> parse_playlist/parse_song 的真实链路，
// 不访问网络、不读配置、不连库。

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "providers/netease/api/client.h"
#include "providers/netease/api/transport.h"

namespace {

using api_enhanced::FakeNeteaseTransport;
using api_enhanced::NeteaseClient;
using api_enhanced::NeteaseClientOptions;
using api_enhanced::NeteaseTransport;

// 复刻报障歌单的形状：数字字段全部被字符串化。
constexpr const char *kPlaylistDetailBody = R"json({
  "code": 200,
  "playlist": {
    "id": "5246228300",
    "name": "测试歌单",
    "coverImgUrl": "http://example.test/cover.jpg",
    "trackCount": "42",
    "updateTime": "1700000000000",
    "description": "描述",
    "tags": ["流行"],
    "creator": { "nickname": "作者" }
  }
})json";

// /playlist/track/all 的曲目形状，同样把数字写成字符串（cd 是最典型的一例）。
constexpr const char *kPlaylistTracksBody = R"json({
  "code": 200,
  "songs": [
    {
      "id": "186016",
      "name": "晴天",
      "dt": "269000",
      "fee": 0,
      "no": "1",
      "cd": "1",
      "publishTime": "1056931200000",
      "ar": [{ "id": "6452", "name": "周杰伦" }],
      "al": {
        "id": "18875",
        "name": "叶惠美",
        "picUrl": "http://example.test/al.jpg"
      }
    }
  ]
})json";

struct Fixture {
  std::shared_ptr<FakeNeteaseTransport> transport =
      std::make_shared<FakeNeteaseTransport>();
  NeteaseClient client;

  explicit Fixture(const char *path, const char *body)
      : client(transport, NeteaseClientOptions{}) {
    transport->set_reply(path, {true, body, media_library::ErrorCode::Internal});
  }
};

// 记录每次 song_detail 请求的 ids，并按请求内容返回对应歌曲。FakeNeteaseTransport
// 只能按 path 固定返回一份 body，无法断言分片，所以这里单独做一个脚本化实现。
class RecordingSongDetailTransport final : public NeteaseTransport {
public:
  struct Request {
    std::vector<std::string> ids;
  };

  std::vector<Request> requests;
  int fail_on_request = -1;

  media_library::Result<api_enhanced::NeteaseResponse>
  get(const std::string &path,
      const std::vector<std::pair<std::string, std::string>> &query,
      const media_library::CallContext &ctx) override {
    (void)ctx;
    Request request;
    if (path == "/song/detail") {
      for (const auto &param : query) {
        if (param.first == "ids") {
          split_ids(param.second, request.ids);
        }
      }
    }
    requests.push_back(request);

    if (static_cast<int>(requests.size()) - 1 == fail_on_request) {
      return media_library::Result<api_enhanced::NeteaseResponse>::failure(
          media_library::Error::make(media_library::ErrorCode::ProviderUnavailable,
                                     "injected chunk failure"));
    }

    std::string body = R"json({"code":200,"songs":[)json";
    for (std::size_t i = 0; i < request.ids.size(); ++i) {
      if (i != 0) {
        body += ',';
      }
      const std::string &id = request.ids[i];
      body += R"json({"id":)json";
      body += id;
      body += R"json(,"name":"song )json";
      body += id;
      body += R"json(","dt":1000,"fee":0,"no":1,"ar":[],"al":{"id":1,"name":"album"}})json";
    }
    body += "]}";
    return media_library::Result<api_enhanced::NeteaseResponse>::success(
        api_enhanced::NeteaseResponse{std::move(body), {}});
  }

private:
  static void split_ids(const std::string &value,
                        std::vector<std::string> &out) {
    std::size_t start = 0;
    while (start <= value.size()) {
      const std::size_t comma = value.find(',', start);
      const std::size_t end =
          comma == std::string::npos ? value.size() : comma;
      if (end > start) {
        out.push_back(value.substr(start, end - start));
      }
      if (comma == std::string::npos) {
        break;
      }
      start = comma + 1;
    }
  }
};

} // namespace

TEST(NeteaseSongDetailBatchTest, SplitsIntoChunksOfTwoHundred) {
  auto transport = std::make_shared<RecordingSongDetailTransport>();
  NeteaseClient client(transport, NeteaseClientOptions{});

  std::vector<std::int64_t> ids;
  for (std::int64_t id = 1; id <= 450; ++id) {
    ids.push_back(id);
  }

  const auto result =
      client.song_detail(ids, media_library::CallContext{});
  ASSERT_TRUE(result.ok()) << result.error().message;
  ASSERT_EQ(result.value().size(), 450u);
  for (std::size_t i = 0; i < ids.size(); ++i) {
    EXPECT_EQ(result.value()[i].id, ids[i]);
  }

  ASSERT_EQ(transport->requests.size(), 3u);
  const std::vector<std::size_t> expected_sizes = {200, 200, 50};
  for (std::size_t i = 0; i < expected_sizes.size(); ++i) {
    EXPECT_EQ(transport->requests[i].ids.size(), expected_sizes[i]);
  }
  EXPECT_EQ(transport->requests[0].ids.front(), "1");
  EXPECT_EQ(transport->requests[0].ids.back(), "200");
  EXPECT_EQ(transport->requests[1].ids.front(), "201");
  EXPECT_EQ(transport->requests[2].ids.back(), "450");
}

TEST(NeteaseSongDetailBatchTest, EmptyIdsDoesNotCallUpstream) {
  auto transport = std::make_shared<RecordingSongDetailTransport>();
  NeteaseClient client(transport, NeteaseClientOptions{});

  const auto result =
      client.song_detail({}, media_library::CallContext{});
  ASSERT_TRUE(result.ok()) << result.error().message;
  EXPECT_TRUE(result.value().empty());
  EXPECT_TRUE(transport->requests.empty());
}

TEST(NeteaseSongDetailBatchTest, FailsWholeBatchWhenAnyChunkFails) {
  auto transport = std::make_shared<RecordingSongDetailTransport>();
  transport->fail_on_request = 1;
  NeteaseClient client(transport, NeteaseClientOptions{});

  std::vector<std::int64_t> ids;
  for (std::int64_t id = 1; id <= 450; ++id) {
    ids.push_back(id);
  }

  const auto result =
      client.song_detail(ids, media_library::CallContext{});
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, media_library::ErrorCode::ProviderUnavailable);
  EXPECT_EQ(transport->requests.size(), 2u);
}

TEST(NeteaseNumericFieldTest, PlaylistDetailAcceptsStringifiedNumbers) {
  Fixture fixture("/playlist/detail", kPlaylistDetailBody);

  const media_library::Result<api_enhanced::NeteasePlaylist> result =
      fixture.client.playlist(5246228300, media_library::CallContext{});

  ASSERT_TRUE(result.ok()) << result.error().message;
  const api_enhanced::NeteasePlaylist &playlist = result.value();
  EXPECT_EQ(playlist.id, 5246228300);
  EXPECT_EQ(playlist.name, "测试歌单");
  EXPECT_EQ(playlist.cover_img_url, "http://example.test/cover.jpg");
  EXPECT_EQ(playlist.track_count, 42);
  EXPECT_EQ(playlist.update_time_ms, 1700000000000LL);
  EXPECT_EQ(playlist.creator_name, "作者");
  EXPECT_EQ(playlist.description, "描述");
  ASSERT_EQ(playlist.tags.size(), 1u);
  EXPECT_EQ(playlist.tags[0], "流行");
  EXPECT_EQ(fixture.transport->last_path(), "/playlist/detail");
}

TEST(NeteaseNumericFieldTest, PlaylistTracksAcceptsStringifiedNumbers) {
  Fixture fixture("/playlist/track/all", kPlaylistTracksBody);

  const media_library::Result<api_enhanced::NeteasePage<api_enhanced::NeteaseSong>>
      result = fixture.client.playlist_tracks(5246228300, 100, 0,
                                              media_library::CallContext{});

  ASSERT_TRUE(result.ok()) << result.error().message;
  const auto &page = result.value();
  ASSERT_EQ(page.items.size(), 1u);

  const api_enhanced::NeteaseSong &song = page.items[0];
  EXPECT_EQ(song.id, 186016);
  EXPECT_EQ(song.name, "晴天");
  EXPECT_EQ(song.duration_ms, 269000);
  EXPECT_EQ(song.no, 1);
  EXPECT_EQ(song.cd, 1);
  EXPECT_EQ(song.publish_time_ms, 1056931200000LL);
  ASSERT_EQ(song.artists.size(), 1u);
  EXPECT_EQ(song.artists[0].id, 6452);
  EXPECT_EQ(song.album.id, 18875);
  EXPECT_EQ(fixture.transport->last_path(), "/playlist/track/all");
}