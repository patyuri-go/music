// 网易云 PlaylistWriter 写接口测试。
//
// 两层覆盖：
//   1. NeteaseClient：写端点 cookie 白名单、写专用错误映射、create id 解析、
//      空列表/非法 id 的本地短路。
//   2. NeteaseLibrary：七个写方法的编排、无 cookie 快败、输入校验、写锁语义
//      相关的可观察行为（同一实例串行）、写后快照与缓存失效。
//
// 不访问网络：客户端测试用按 path 返回脚本 JSON 的 transport；库测试用有状态
// 内存歌单 transport，真实走完 create/detail/track-all/tracks 请求链。

#include <gtest/gtest.h>

#include <json/json.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "cache/metadata_cache.h"
#include "core/error.h"
#include "media/domain.h"
#include "media/library.h"
#include "media/source_ref.h"
#include "providers/netease/api/client.h"
#include "providers/netease/api/transport.h"
#include "providers/netease/netease_library.h"

namespace {

using api_enhanced::NeteaseClient;
using api_enhanced::NeteaseClientOptions;
using api_enhanced::NeteaseResponse;
using api_enhanced::NeteaseTransport;
using media_library::Album;
using media_library::AlbumInfo;
using media_library::Artist;
using media_library::ArtistInfo;
using media_library::CallContext;
using media_library::EntityType;
using media_library::Error;
using media_library::ErrorCode;
using media_library::IMetadataCache;
using media_library::MetadataCacheConfig;
using media_library::MetadataCacheKey;
using media_library::NeteaseLibrary;
using media_library::Playlist;
using media_library::PlaylistRef;
using media_library::Result;
using media_library::Status;
using media_library::Track;
using media_library::TrackRef;
using musicd::RequestCancel;

using Query = std::vector<std::pair<std::string, std::string>>;

bool has_param(const Query &query, const std::string &name,
               const std::string &value) {
  for (const auto &pair : query) {
    if (pair.first == name && pair.second == value) {
      return true;
    }
  }
  return false;
}

std::string param(const Query &query, const std::string &name) {
  for (const auto &pair : query) {
    if (pair.first == name) {
      return pair.second;
    }
  }
  return {};
}

PlaylistRef playlist_ref(std::int64_t id) {
  return PlaylistRef{"netease-main", EntityType::Playlist,
                     std::to_string(id)};
}

TrackRef track_ref(std::int64_t id) {
  return TrackRef{"netease-main", EntityType::Track, std::to_string(id)};
}

Result<NeteaseResponse> transport_failure(ErrorCode code,
                                          const std::string &message) {
  return Result<NeteaseResponse>::failure(Error::make(code, message));
}

Result<NeteaseResponse> transport_success(std::string body) {
  return Result<NeteaseResponse>::success(
      NeteaseResponse{std::move(body), {}});
}

// 按 path 返回预设 JSON；记录最后一次 query，便于断言 cookie 与参数。
class ScriptedTransport final : public NeteaseTransport {
public:
  Result<NeteaseResponse>
  get(const std::string &path, const Query &query,
      const CallContext &) override {
    last_path = path;
    last_query = query;
    ++counts[path];
    cookie_by_path[path] = [&] {
      for (const auto &pair : query) {
        if (pair.first == "cookie") {
          return true;
        }
      }
      return false;
    }();
    const auto it = bodies.find(path);
    if (it == bodies.end()) {
      return transport_failure(ErrorCode::NotFound, "no scripted reply");
    }
    return transport_success(it->second);
  }

  std::map<std::string, std::string> bodies;
  std::map<std::string, int> counts;
  std::map<std::string, bool> cookie_by_path;
  std::string last_path;
  Query last_query;
};

// 有状态的内存歌单服务：创建/改名/改描述/加删曲/清空/删除 + 读快照。
class StatefulTransport final : public NeteaseTransport {
public:
  struct StoredPlaylist {
    std::int64_t id{0};
    std::string name;
    std::string description;
    std::vector<std::int64_t> tracks;
  };

  Result<NeteaseResponse>
  get(const std::string &path, const Query &query,
      const CallContext &) override {
    last_path = path;
    last_query = query;
    ++calls;
    const bool cookie = [&] {
      for (const auto &pair : query) {
        if (pair.first == "cookie") {
          return true;
        }
      }
      return false;
    }();
    if (is_write_path(path)) {
      ++write_calls;
      if (cookie) {
        ++write_with_cookie;
      } else {
        ++write_without_cookie;
      }
    }

    if (path == "/playlist/create") {
      const std::string name = param(query, "name");
      if (name.empty()) {
        return transport_success(R"({"code":400,"message":"bad name"})");
      }
      const std::int64_t id = next_id++;
      playlists[id] = StoredPlaylist{id, name, "", {}};
      last_created_id = id;
      return transport_success("{\"code\":200,\"id\":" +
                               std::to_string(id) + "}");
    }
    if (path == "/playlist/desc/update") {
      const std::int64_t id = id_param(query, "id");
      auto it = playlists.find(id);
      if (it == playlists.end()) {
        return transport_success(R"({"code":404,"message":"missing"})");
      }
      if (fail_description) {
        return transport_success(
            R"({"code":500,"message":"description failed"})");
      }
      it->second.description = param(query, "desc");
      return transport_success(R"({"code":200})");
    }
    if (path == "/playlist/name/update") {
      const std::int64_t id = id_param(query, "id");
      auto it = playlists.find(id);
      if (it == playlists.end()) {
        return transport_success(R"({"code":404,"message":"missing"})");
      }
      it->second.name = param(query, "name");
      return transport_success(R"({"code":200})");
    }
    if (path == "/playlist/delete") {
      playlists.erase(id_param(query, "id"));
      return transport_success(R"({"code":200})");
    }
    if (path == "/playlist/tracks") {
      return mutate_tracks(query);
    }
    if (path == "/playlist/detail") {
      return detail(query);
    }
    if (path == "/playlist/track/all") {
      return track_all(query);
    }
    return transport_failure(ErrorCode::NotFound, "unhandled fake path");
  }

  static bool is_write_path(const std::string &path) {
    return path == "/playlist/create" || path == "/playlist/desc/update" ||
           path == "/playlist/name/update" || path == "/playlist/delete" ||
           path == "/playlist/tracks";
  }

  std::map<std::int64_t, StoredPlaylist> playlists;
  std::int64_t next_id{9000};
  std::int64_t last_created_id{0};
  int calls{0};
  int write_calls{0};
  int write_with_cookie{0};
  int write_without_cookie{0};
  bool fail_description{false};
  std::string last_path;
  Query last_query;

private:
  static std::int64_t id_param(const Query &query, const std::string &name) {
    const std::string raw = param(query, name);
    try {
      return std::stoll(raw);
    } catch (const std::exception &) {
      return 0;
    }
  }

  static std::vector<std::int64_t> ids_param(const std::string &raw) {
    std::vector<std::int64_t> ids;
    std::size_t begin = 0;
    while (begin <= raw.size()) {
      const std::size_t comma = raw.find(',', begin);
      const std::string part =
          raw.substr(begin, comma == std::string::npos ? std::string::npos
                                                       : comma - begin);
      if (!part.empty()) {
        try {
          ids.push_back(std::stoll(part));
        } catch (const std::exception &) {
        }
      }
      if (comma == std::string::npos) {
        break;
      }
      begin = comma + 1;
    }
    return ids;
  }

  Result<NeteaseResponse> mutate_tracks(const Query &query) {
    const std::int64_t id = id_param(query, "pid");
    auto it = playlists.find(id);
    if (it == playlists.end()) {
      return transport_success(R"({"code":404,"message":"missing"})");
    }
    const std::string op = param(query, "op");
    const std::vector<std::int64_t> ids =
        ids_param(param(query, "tracks"));
    if (op == "add") {
      it->second.tracks.insert(it->second.tracks.end(), ids.begin(),
                               ids.end());
    } else if (op == "del") {
      for (const std::int64_t track_id : ids) {
        it->second.tracks.erase(
            std::remove(it->second.tracks.begin(), it->second.tracks.end(),
                        track_id),
            it->second.tracks.end());
      }
    } else {
      return transport_success(R"({"code":400,"message":"bad op"})");
    }
    return transport_success(R"({"code":200})");
  }

  Result<NeteaseResponse> detail(const Query &query) {
    const std::int64_t id = id_param(query, "id");
    const auto it = playlists.find(id);
    if (it == playlists.end()) {
      return transport_success(R"({"code":404,"message":"missing"})");
    }
    Json::Value playlist;
    playlist["id"] = static_cast<Json::Int64>(it->second.id);
    playlist["name"] = it->second.name;
    playlist["description"] = it->second.description;
    playlist["trackCount"] =
        static_cast<Json::UInt64>(it->second.tracks.size());
    playlist["coverImgUrl"] = "";
    playlist["creator"] = Json::Value(Json::objectValue);
    playlist["creator"]["nickname"] = "fixture";
    Json::Value root;
    root["code"] = 200;
    root["playlist"] = std::move(playlist);
    Json::StreamWriterBuilder writer;
    writer["indentation"] = "";
    return transport_success(Json::writeString(writer, root));
  }

  Result<NeteaseResponse> track_all(const Query &query) {
    const std::int64_t id = id_param(query, "id");
    const auto it = playlists.find(id);
    if (it == playlists.end()) {
      return transport_success(R"({"code":404,"message":"missing"})");
    }
    const std::size_t offset = [&] {
      try {
        return static_cast<std::size_t>(std::stoull(param(query, "offset")));
      } catch (const std::exception &) {
        return std::size_t{0};
      }
    }();
    const std::size_t limit = [&] {
      try {
        return static_cast<std::size_t>(std::stoull(param(query, "limit")));
      } catch (const std::exception &) {
        return std::size_t{500};
      }
    }();
    Json::Value songs(Json::arrayValue);
    for (std::size_t i = offset;
         i < it->second.tracks.size() && i < offset + limit; ++i) {
      Json::Value song;
      song["id"] = static_cast<Json::Int64>(it->second.tracks[i]);
      song["name"] = "song " + std::to_string(it->second.tracks[i]);
      song["dt"] = 1000;
      song["fee"] = 0;
      song["no"] = static_cast<Json::UInt64>(i + 1);
      song["ar"] = Json::Value(Json::arrayValue);
      song["al"] = Json::Value(Json::objectValue);
      song["al"]["id"] = 0;
      song["al"]["name"] = "";
      songs.append(std::move(song));
    }
    Json::Value root;
    root["code"] = 200;
    root["songs"] = std::move(songs);
    Json::StreamWriterBuilder writer;
    writer["indentation"] = "";
    return transport_success(Json::writeString(writer, root));
  }
};

// 只记录 invalidate 的缓存实现；写方法不读缓存，六个 getter 不会被调用。
class InvalidationCache final : public IMetadataCache {
public:
  Result<std::shared_ptr<const Track>>
  get_track(const MetadataCacheKey &, const MetadataCacheConfig &,
            std::function<Result<Track>()>,
            std::function<Result<Track>(RequestCancel &)>) override {
    return unused<Track>();
  }
  Result<std::shared_ptr<const Album>>
  get_album(const MetadataCacheKey &, const MetadataCacheConfig &,
            std::function<Result<Album>()>,
            std::function<Result<Album>(RequestCancel &)>) override {
    return unused<Album>();
  }
  Result<std::shared_ptr<const Artist>>
  get_artist(const MetadataCacheKey &, const MetadataCacheConfig &,
             std::function<Result<Artist>()>,
             std::function<Result<Artist>(RequestCancel &)>) override {
    return unused<Artist>();
  }
  Result<std::shared_ptr<const AlbumInfo>>
  get_album_info(const MetadataCacheKey &, const MetadataCacheConfig &,
                 std::function<Result<AlbumInfo>()>,
                 std::function<Result<AlbumInfo>(RequestCancel &)>) override {
    return unused<AlbumInfo>();
  }
  Result<std::shared_ptr<const ArtistInfo>>
  get_artist_info(const MetadataCacheKey &, const MetadataCacheConfig &,
                  std::function<Result<ArtistInfo>()>,
                  std::function<Result<ArtistInfo>(RequestCancel &)>) override {
    return unused<ArtistInfo>();
  }
  Result<std::shared_ptr<const Playlist>>
  get_playlist(const MetadataCacheKey &, const MetadataCacheConfig &,
               std::function<Result<Playlist>()>,
               std::function<Result<Playlist>(RequestCancel &)>) override {
    return unused<Playlist>();
  }
  Result<std::vector<media_library::TrackBatchItem>>
  get_tracks(const std::vector<MetadataCacheKey> &keys,
             const MetadataCacheConfig &config,
             media_library::BatchFetch batch_fetch,
             media_library::BatchRevalidate batch_revalidate) override {
    std::vector<media_library::TrackBatchItem> out;
    out.reserve(keys.size());
    for (const MetadataCacheKey &key : keys) {
      auto fetch = [batch_fetch, key]() -> Result<Track> {
        if (!batch_fetch) {
          return Result<Track>::failure(Error::make(
              ErrorCode::InvalidRequest, "batch fetch is required"));
        }
        auto fetched = batch_fetch(std::vector<MetadataCacheKey>{key});
        if (!fetched.ok()) {
          return Result<Track>::failure(fetched.error());
        }
        if (fetched.value().size() != 1) {
          return Result<Track>::failure(Error::make(
              ErrorCode::Internal, "batch fetch returned wrong item count"));
        }
        return std::move(fetched.value().front());
      };
      std::function<Result<Track>(RequestCancel &)> revalidate;
      if (batch_revalidate) {
        revalidate = [batch_revalidate, key](RequestCancel &cancel) {
          auto refreshed =
              batch_revalidate(std::vector<MetadataCacheKey>{key}, cancel);
          if (!refreshed.ok()) {
            return Result<Track>::failure(refreshed.error());
          }
          if (refreshed.value().size() != 1) {
            return Result<Track>::failure(Error::make(
                ErrorCode::Internal,
                "batch revalidate returned wrong item count"));
          }
          return std::move(refreshed.value().front());
        };
      }
      auto cached =
          get_track(key, config, std::move(fetch), std::move(revalidate));
      if (!cached.ok()) {
        out.push_back(media_library::TrackBatchItem::failure(cached.error()));
      } else if (!cached.value()) {
        out.push_back(media_library::TrackBatchItem::failure(Error::make(
            ErrorCode::Internal, "cache returned null track")));
      } else {
        out.push_back(media_library::TrackBatchItem::success(*cached.value()));
      }
    }
    return Result<std::vector<media_library::TrackBatchItem>>::success(
        std::move(out));
  }

  void invalidate(const MetadataCacheKey &key) override {
    ++invalidations;
    last_key = key;
  }

  int invalidations{0};
  MetadataCacheKey last_key;

private:
  template <typename T>
  static Result<std::shared_ptr<const T>> unused() {
    return Result<std::shared_ptr<const T>>::failure(
        Error::make(ErrorCode::Internal, "unused fake cache"));
  }
};

struct LibraryFixture {
  std::shared_ptr<StatefulTransport> transport =
      std::make_shared<StatefulTransport>();
  std::shared_ptr<InvalidationCache> cache =
      std::make_shared<InvalidationCache>();
  std::shared_ptr<NeteaseClient> client;
  std::shared_ptr<NeteaseLibrary> library;

  explicit LibraryFixture(std::string cookie = "MUSIC_U=fixture") {
    NeteaseClientOptions options;
    options.cookie = std::move(cookie);
    client = std::make_shared<NeteaseClient>(transport, std::move(options));
    library = std::make_shared<NeteaseLibrary>(
        "netease-main", "Netease", client, "", nullptr, cache,
        std::chrono::milliseconds{1000});
    library->initialize();
  }
};

TEST(NeteasePlaylistWriteClientTest, WriteEndpointsCarryCookie) {
  auto transport = std::make_shared<ScriptedTransport>();
  transport->bodies["/playlist/create"] = R"({"code":200,"id":42})";
  transport->bodies["/playlist/desc/update"] = R"({"code":200})";
  transport->bodies["/playlist/name/update"] = R"({"code":200})";
  transport->bodies["/playlist/tracks"] = R"({"code":200})";
  transport->bodies["/playlist/delete"] = R"({"code":200})";

  NeteaseClientOptions options;
  options.cookie = "MUSIC_U=abc";
  NeteaseClient client(transport, std::move(options));

  const CallContext ctx;
  auto created = client.create_playlist("name", ctx);
  ASSERT_TRUE(created.ok()) << created.error().message;
  EXPECT_EQ(created.value(), 42);
  EXPECT_TRUE(transport->cookie_by_path["/playlist/create"]);

  ASSERT_TRUE(client.update_playlist_description(42, "desc", ctx).ok());
  EXPECT_TRUE(transport->cookie_by_path["/playlist/desc/update"]);

  ASSERT_TRUE(client.rename_playlist(42, "new name", ctx).ok());
  EXPECT_TRUE(transport->cookie_by_path["/playlist/name/update"]);

  ASSERT_TRUE(client.add_playlist_tracks(42, {1, 2}, ctx).ok());
  EXPECT_TRUE(transport->cookie_by_path["/playlist/tracks"]);

  ASSERT_TRUE(client.remove_playlist_tracks(42, {1}, ctx).ok());
  EXPECT_TRUE(transport->cookie_by_path["/playlist/tracks"]);

  ASSERT_TRUE(client.delete_playlist(42, ctx).ok());
  EXPECT_TRUE(transport->cookie_by_path["/playlist/delete"]);
}

TEST(NeteasePlaylistWriteClientTest, WriteErrorsUseWriteMapping) {
  auto transport = std::make_shared<ScriptedTransport>();
  auto options = NeteaseClientOptions{};
  options.cookie = "MUSIC_U=abc";
  NeteaseClient client(transport, std::move(options));
  const CallContext ctx;

  transport->bodies["/playlist/create"] =
      R"({"code":400,"message":"bad request"})";
  auto bad_request = client.create_playlist("", ctx);
  ASSERT_FALSE(bad_request.ok());
  EXPECT_EQ(bad_request.error().code, ErrorCode::InvalidRequest);

  transport->bodies["/playlist/delete"] =
      R"({"code":404,"message":"playlist missing"})";
  auto missing = client.delete_playlist(42, ctx);
  ASSERT_FALSE(missing.ok());
  EXPECT_EQ(missing.error().code, ErrorCode::NotFound);

  transport->bodies["/playlist/tracks"] =
      R"({"code":301,"message":"login required"})";
  auto auth = client.add_playlist_tracks(42, {1}, ctx);
  ASSERT_FALSE(auth.ok());
  EXPECT_EQ(auth.error().code, ErrorCode::AuthRequired);
  EXPECT_TRUE(auth.error().restriction.has_value());

  transport->bodies["/playlist/tracks"] =
      R"({"code":-460,"message":"cheating"})";
  auto limited = client.remove_playlist_tracks(42, {1}, ctx);
  ASSERT_FALSE(limited.ok());
  EXPECT_EQ(limited.error().code, ErrorCode::RateLimited);
  EXPECT_TRUE(limited.error().retryable);

  transport->bodies["/playlist/name/update"] =
      R"({"code":512,"message":"unknown"})";
  auto unknown = client.rename_playlist(42, "x", ctx);
  ASSERT_FALSE(unknown.ok());
  EXPECT_EQ(unknown.error().code, ErrorCode::ProviderUnavailable);
  EXPECT_TRUE(unknown.error().retryable);
}

TEST(NeteasePlaylistWriteClientTest, CreateIdFallsBackToNestedShapes) {
  auto transport = std::make_shared<ScriptedTransport>();
  auto options = NeteaseClientOptions{};
  options.cookie = "MUSIC_U=abc";
  NeteaseClient client(transport, std::move(options));
  const CallContext ctx;

  transport->bodies["/playlist/create"] =
      R"({"code":200,"data":{"playlist":{"id":123}}})";
  auto nested = client.create_playlist("x", ctx);
  ASSERT_TRUE(nested.ok()) << nested.error().message;
  EXPECT_EQ(nested.value(), 123);

  transport->bodies["/playlist/create"] = R"({"code":200})";
  auto missing = client.create_playlist("x", ctx);
  ASSERT_FALSE(missing.ok());
  EXPECT_EQ(missing.error().code, ErrorCode::ProviderUnavailable);
}

TEST(NeteasePlaylistWriteClientTest, EmptyListsAndInvalidIdsShortCircuit) {
  auto transport = std::make_shared<ScriptedTransport>();
  auto options = NeteaseClientOptions{};
  options.cookie = "MUSIC_U=abc";
  NeteaseClient client(transport, std::move(options));
  const CallContext ctx;

  ASSERT_TRUE(client.add_playlist_tracks(42, {}, ctx).ok());
  ASSERT_TRUE(client.remove_playlist_tracks(42, {}, ctx).ok());
  EXPECT_EQ(transport->counts["/playlist/tracks"], 0);

  auto bad_id = client.delete_playlist(0, ctx);
  ASSERT_FALSE(bad_id.ok());
  EXPECT_EQ(bad_id.error().code, ErrorCode::InvalidRequest);
  EXPECT_EQ(transport->counts["/playlist/delete"], 0);
}

TEST(NeteasePlaylistWriteClientTest, HasCookieUsesConfigAndFallback) {
  auto transport = std::make_shared<ScriptedTransport>();
  NeteaseClient empty(transport, NeteaseClientOptions{});
  EXPECT_FALSE(empty.has_cookie());

  NeteaseClientOptions options;
  options.cookie = "FALLBACK=1";
  NeteaseClient fallback(transport, std::move(options));
  EXPECT_TRUE(fallback.has_cookie());
}

TEST(NeteasePlaylistWriterTest, NoCookieFailsFastAndCapabilityIsAdvertised) {
  LibraryFixture fixture("");
  const CallContext ctx;

  const auto capabilities = fixture.library->capabilities();
  EXPECT_TRUE(capabilities.supports(media_library::CapabilityId::PlaylistWrite));
  EXPECT_TRUE(capabilities.available(media_library::CapabilityId::PlaylistWrite));

  auto created = fixture.library->create_playlist("name", "", ctx);
  ASSERT_FALSE(created.ok());
  EXPECT_EQ(created.error().code, ErrorCode::AuthRequired);
  EXPECT_EQ(fixture.transport->calls, 0);
  EXPECT_EQ(fixture.transport->write_without_cookie, 0);
}

TEST(NeteasePlaylistWriterTest, SevenMethodsOrchestrateAgainstStatefulUpstream) {
  LibraryFixture fixture;
  const CallContext ctx;

  auto created = fixture.library->create_playlist("新歌单", "描述", ctx);
  ASSERT_TRUE(created.ok()) << created.error().message;
  const std::int64_t id = std::stoll(created.value().ref.entity_id);
  EXPECT_EQ(created.value().name, "新歌单");
  EXPECT_EQ(created.value().description, "描述");
  EXPECT_TRUE(created.value().tracks.empty());
  EXPECT_EQ(fixture.transport->write_without_cookie, 0);
  EXPECT_GT(fixture.transport->write_with_cookie, 0);

  const PlaylistRef ref = playlist_ref(id);
  auto added = fixture.library->add_tracks(
      ref, {track_ref(101), track_ref(102)}, /*position=*/0, ctx);
  ASSERT_TRUE(added.ok()) << added.error().message;
  ASSERT_EQ(added.value().tracks.size(), 2u);
  EXPECT_EQ(added.value().tracks[0].ref.entity_id, "101");
  EXPECT_EQ(added.value().tracks[1].ref.entity_id, "102");

  auto removed = fixture.library->remove_tracks(ref, {1}, ctx);
  ASSERT_TRUE(removed.ok()) << removed.error().message;
  ASSERT_EQ(removed.value().tracks.size(), 1u);
  EXPECT_EQ(removed.value().tracks[0].ref.entity_id, "101");

  auto cleared = fixture.library->clear_playlist(ref, ctx);
  ASSERT_TRUE(cleared.ok()) << cleared.error().message;
  EXPECT_TRUE(cleared.value().tracks.empty());

  auto renamed = fixture.library->rename_playlist(ref, "改名", ctx);
  ASSERT_TRUE(renamed.ok()) << renamed.error().message;
  EXPECT_EQ(renamed.value().name, "改名");

  auto moved = fixture.library->move_track(ref, 0, 0, ctx);
  ASSERT_FALSE(moved.ok());
  EXPECT_EQ(moved.error().code, ErrorCode::Unsupported);

  ASSERT_TRUE(fixture.library->delete_playlist(ref, ctx).ok());
  EXPECT_EQ(fixture.transport->playlists.count(id), 0u);
}

TEST(NeteasePlaylistWriterTest, RejectsInvalidRemoveIndicesWithoutWriting) {
  LibraryFixture fixture;
  const CallContext ctx;
  auto created = fixture.library->create_playlist("list", "", ctx);
  ASSERT_TRUE(created.ok()) << created.error().message;
  const PlaylistRef ref = playlist_ref(
      std::stoll(created.value().ref.entity_id));
  ASSERT_TRUE(fixture.library
                  ->add_tracks(ref, {track_ref(1), track_ref(2)}, std::nullopt,
                               ctx)
                  .ok());

  const int writes_before = fixture.transport->write_calls;
  auto duplicate = fixture.library->remove_tracks(ref, {1, 1}, ctx);
  ASSERT_FALSE(duplicate.ok());
  EXPECT_EQ(duplicate.error().code, ErrorCode::InvalidRequest);
  auto out_of_range = fixture.library->remove_tracks(ref, {2}, ctx);
  ASSERT_FALSE(out_of_range.ok());
  EXPECT_EQ(out_of_range.error().code, ErrorCode::InvalidRequest);
  EXPECT_EQ(fixture.transport->write_calls, writes_before);
}

TEST(NeteasePlaylistWriterTest, EmptyOperationsAreNoOpsAndPositionIsIgnored) {
  LibraryFixture fixture;
  const CallContext ctx;
  auto created = fixture.library->create_playlist("list", "", ctx);
  ASSERT_TRUE(created.ok()) << created.error().message;
  const PlaylistRef ref = playlist_ref(
      std::stoll(created.value().ref.entity_id));

  const int writes_before = fixture.transport->write_calls;
  auto empty_add =
      fixture.library->add_tracks(ref, {}, std::nullopt, ctx);
  ASSERT_TRUE(empty_add.ok()) << empty_add.error().message;
  auto empty_remove = fixture.library->remove_tracks(ref, {}, ctx);
  ASSERT_TRUE(empty_remove.ok()) << empty_remove.error().message;
  EXPECT_EQ(fixture.transport->write_calls, writes_before);

  auto appended = fixture.library->add_tracks(
      ref, {track_ref(7)}, /*position=*/0, ctx);
  ASSERT_TRUE(appended.ok()) << appended.error().message;
  ASSERT_EQ(appended.value().tracks.size(), 1u);
  EXPECT_EQ(appended.value().tracks[0].ref.entity_id, "7");
}

TEST(NeteasePlaylistWriterTest, RejectsForeignTrackReferenceBeforeWriting) {
  LibraryFixture fixture;
  const CallContext ctx;
  auto created = fixture.library->create_playlist("list", "", ctx);
  ASSERT_TRUE(created.ok()) << created.error().message;
  const PlaylistRef ref = playlist_ref(
      std::stoll(created.value().ref.entity_id));

  const int writes_before = fixture.transport->write_calls;
  TrackRef foreign{"other", EntityType::Track, "1"};
  auto result = fixture.library->add_tracks(ref, {foreign}, std::nullopt, ctx);
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, ErrorCode::InvalidRequest);
  EXPECT_EQ(fixture.transport->write_calls, writes_before);
}

TEST(NeteasePlaylistWriterTest, InvalidatesCacheAfterSuccessfulWrite) {
  LibraryFixture fixture;
  const CallContext ctx;
  auto created = fixture.library->create_playlist("list", "desc", ctx);
  ASSERT_TRUE(created.ok()) << created.error().message;
  EXPECT_GE(fixture.cache->invalidations, 1);
  EXPECT_EQ(fixture.cache->last_key.ns, "playlist");
  EXPECT_EQ(fixture.cache->last_key.id,
            media_library::to_string(created.value().ref));

  const PlaylistRef ref = playlist_ref(
      std::stoll(created.value().ref.entity_id));
  const int before = fixture.cache->invalidations;
  ASSERT_TRUE(fixture.library
                  ->add_tracks(ref, {track_ref(5)}, std::nullopt, ctx)
                  .ok());
  EXPECT_GT(fixture.cache->invalidations, before);
}

TEST(NeteasePlaylistWriterTest, DescriptionFailureKeepsCreatedPlaylist) {
  LibraryFixture fixture;
  fixture.transport->fail_description = true;
  const CallContext ctx;

  auto created = fixture.library->create_playlist("list", "desc", ctx);
  ASSERT_FALSE(created.ok());
  EXPECT_EQ(created.error().code, ErrorCode::ProviderUnavailable);
  EXPECT_NE(created.error().message.find("歌单已创建"), std::string::npos);
  ASSERT_EQ(fixture.transport->playlists.size(), 1u);
  const auto &stored = fixture.transport->playlists.begin()->second;
  EXPECT_EQ(stored.name, "list");
  EXPECT_TRUE(stored.description.empty());
}

} // namespace
