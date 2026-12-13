// 第三方门面（Subsonic / Jellyfin）字节出口验收测试。
//
// 用法：build/bin/test/third_party_test [host] [main_port] [jellyfin_port]
//                                      [subsonic_port] [storage_port]
//       默认 127.0.0.1:5667 / :9000 / :4533 / :15666
//
// 关注两件事：
//   1. 字节出口与原生 api 完全一致 —— 远程流是 push + chunked，绝不带
//      Content-Length；Range 仍然生效（206 + Content-Range）。
//   2. 错误体按各自协议信封输出，响应头不分协议（Retry-After 照发）。
//
// 退出码 0 表示全部通过。

#include "fixture_ids.h"
#include "test_http.h"

#include <json/json.h>

#include <cstdlib>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

using test_http::Response;

int g_pass = 0;
int g_fail = 0;

void check(bool ok, const std::string &msg) {
  if (ok) {
    ++g_pass;
    std::cout << "  PASS  " << msg << "\n";
  } else {
    ++g_fail;
    std::cout << "  FAIL  " << msg << "\n";
  }
}

std::string env(const char *key, const std::string &fallback = {}) {
  const char *value = std::getenv(key);
  return value == nullptr ? fallback : std::string{value};
}

std::string requireEnv(const char *key) {
  const std::string value = env(key);
  if (value.empty()) {
    std::cerr << "缺少环境变量 " << key << "（先运行 test_fixture seed）\n";
    std::exit(2);
  }
  return value;
}

struct Config {
  std::string host{"127.0.0.1"};
  int port{5667};
  int jf_port{9000};
  int subsonic_port{4533};
  int storage_port{15666};
};

Response get(const Config &cfg, int port, const std::string &path,
             const std::vector<std::string> &headers = {}) {
  return test_http::httpRequest(cfg.host, port, "GET", path, {}, headers);
}

Response head(const Config &cfg, int port, const std::string &path) {
  return test_http::httpRequest(cfg.host, port, "HEAD", path);
}

Json::Value parse(const std::string &body) {
  Json::Value value;
  Json::CharReaderBuilder builder;
  std::string errors;
  std::istringstream input(body);
  if (!Json::parseFromStream(builder, input, &value, &errors)) {
    return Json::Value();
  }
  return value;
}

void control(const Config &cfg, const std::string &entity,
             const std::string &json) {
  test_http::httpRequest(cfg.host, cfg.storage_port, "POST",
                         "/__control/entity/" + entity, json);
}

void resetStorage(const Config &cfg) {
  test_http::httpRequest(cfg.host, cfg.storage_port, "POST",
                         "/__control/reset");
}

std::string urlEncodeRef(const std::string &ref) {
  // 只编码 query 里会咬人的字符；冒号在 query 中是合法的。
  std::string out;
  for (char c : ref) {
    if (c == '&' || c == '#' || c == '+' || c == ' ') {
      out += '%';
      const char hex[] = "0123456789ABCDEF";
      out += hex[(static_cast<unsigned char>(c) >> 4) & 0xF];
      out += hex[static_cast<unsigned char>(c) & 0xF];
    } else {
      out.push_back(c);
    }
  }
  return out;
}

// 三个门面必须给出完全一致的字节契约：远程流 chunked、无 Content-Length、
// 仍然声明 Accept-Ranges。
void checkChunkedStream(const Response &res, const std::string &label,
                        std::size_t expect_bytes) {
  check(res.status == 200,
        label + " -> 200（实际 " + std::to_string(res.status) + "）");
  check(res.header("content-length").empty(),
        label + " 不得带 Content-Length（实际 " + res.header("content-length") +
            "）");
  check(res.header("transfer-encoding") == "chunked",
        label + " 是 chunked（实际 " + res.header("transfer-encoding") + "）");
  check(res.header("accept-ranges") == "bytes",
        label + " 声明 Accept-Ranges: bytes（实际 " +
            res.header("accept-ranges") + "）");
  if (expect_bytes > 0) {
    check(res.body.size() == expect_bytes,
        label + " 字节数 = " + std::to_string(expect_bytes) + "（实际 " +
            std::to_string(res.body.size()) + "）");
  }
}

void checkRangeStream(const Response &res, const std::string &label,
                      std::size_t expect_bytes, const std::string &total) {
  check(res.status == 206,
        label + " -> 206（实际 " + std::to_string(res.status) + "）");
  check(res.header("content-length").empty(),
        label + " 不得带 Content-Length（实际 " + res.header("content-length") +
            "）");
  check(res.header("transfer-encoding") == "chunked",
        label + " 是 chunked（实际 " + res.header("transfer-encoding") + "）");
  check(res.header("content-range") ==
            "bytes 0-" + std::to_string(expect_bytes - 1) + "/" + total,
        label + " Content-Range（实际 " + res.header("content-range") + "）");
  check(res.body.size() == expect_bytes,
        label + " 字节数 = " + std::to_string(expect_bytes) + "（实际 " +
            std::to_string(res.body.size()) + "）");
}

void runSubsonic(const Config &cfg) {
  const std::string track_ref = requireEnv(fixture::kEnvTrackRoleRef);
  const std::string album_ref = requireEnv(fixture::kEnvAlbumRef);
  const std::string unlinked_ref = requireEnv(fixture::kEnvTrackUnlinkedNullRef);
  const std::string total = std::to_string(fixture::kSizeBytes);

  std::cout << "\n== Subsonic：字节出口与原生一致 ==\n";
  const std::string stream_path =
      "/rest/stream?id=" + urlEncodeRef(track_ref);
  checkChunkedStream(get(cfg, cfg.subsonic_port, stream_path),
                     "getStream(GET)", fixture::kSizeBytes);

  // HEAD 走同一个池，只回头。已知长度时仍发 Content-Length。
  const Response head_res = head(cfg, cfg.subsonic_port, stream_path);
  check(head_res.status == 200,
        "getStream(HEAD) -> 200（实际 " + std::to_string(head_res.status) + "）");
  check(head_res.body.empty(), "getStream(HEAD) 无 body");
  check(head_res.header("content-length") == total,
        "getStream(HEAD) Content-Length = " + total + "（实际 " +
            head_res.header("content-length") + "）");

  checkRangeStream(
      get(cfg, cfg.subsonic_port, stream_path, {"Range: bytes=0-1023"}),
      "getStream(Range)", 1024, total);

  // download 与 stream 是同一字节来源，Range 语义也一致。
  const std::string download_path =
      "/rest/download?id=" + urlEncodeRef(track_ref);
  checkRangeStream(
      get(cfg, cfg.subsonic_port, download_path, {"Range: bytes=0-511"}),
      "download(Range)", 512, total);

  std::cout << "\n== Subsonic：错误体用 subsonic-response 信封 ==\n";
  // 没有 entity、也没有链接的曲目：解析成功但取流失败，走 worker 内错误分支。
  const Response not_found =
      get(cfg, cfg.subsonic_port,
          "/rest/stream?id=" + urlEncodeRef(unlinked_ref));
  check(not_found.status == 200,
        "取流失败仍回 HTTP 200（Subsonic 规范，实际 " +
            std::to_string(not_found.status) + "）");
  const Json::Value envelope = parse(not_found.body);
  check(envelope.isMember("subsonic-response"),
        "错误体是 subsonic-response 信封（实际 " + not_found.body + "）");
  const Json::Value &sr = envelope["subsonic-response"];
  check(sr.isObject() && sr["status"].asString() == "failed",
        "信封 status = failed");
  check(sr.isObject() && sr.isMember("error") && sr["error"].isObject(),
        "信封带 error 对象");
  check(sr.isObject() && sr["error"]["code"].asInt() == 70,
        "not_found -> Subsonic code 70（实际 " +
            std::to_string(sr["error"]["code"].asInt()) + "）");

  // 取流路径上不存在的引用同样是信封，而不是裸 JSON。
  const Response bad_ref =
      get(cfg, cfg.subsonic_port, "/rest/stream?id=local-main:track:999999");
  check(bad_ref.status == 200, "未知引用回 HTTP 200（实际 " +
                                   std::to_string(bad_ref.status) + "）");
  const Json::Value bad_env = parse(bad_ref.body);
  check(bad_env.isMember("subsonic-response") &&
            bad_env["subsonic-response"]["status"].asString() == "failed",
        "未知引用也走 subsonic-response 信封");

  std::cout << "\n== Subsonic：封面 ==\n";
  const std::string cover_path =
      "/rest/getCoverArt?id=" + urlEncodeRef(album_ref);
  const Response cover = get(cfg, cfg.subsonic_port, cover_path);
  check(cover.status == 200,
        "getCoverArt -> 200（实际 " + std::to_string(cover.status) + "）");
  check(cover.body.size() >= 2 &&
            static_cast<unsigned char>(cover.body[0]) == 0xFF &&
            static_cast<unsigned char>(cover.body[1]) == 0xD8,
        "封面字节含 JPEG magic");
  const std::string etag = cover.header("etag");
  check(!etag.empty(), "封面带 ETag");
  const Response not_modified =
      get(cfg, cfg.subsonic_port, cover_path, {"If-None-Match: " + etag});
  check(not_modified.status == 304,
        "If-None-Match 命中 -> 304（实际 " +
            std::to_string(not_modified.status) + "）");

  // 尺寸由出口统一解析：本地库不缩放，忽略尺寸仍回原图，ETag 不变。
  const Response sized = get(cfg, cfg.subsonic_port, cover_path + "&size=64");
  check(sized.status == 200,
        "getCoverArt(size=64) -> 200（实际 " +
            std::to_string(sized.status) + "）");
  check(sized.body == cover.body, "本地库忽略 size，回原图字节");
  check(sized.header("etag") == etag, "忽略尺寸时 ETag 不变（实际 " +
                                         sized.header("etag") + "）");

  std::cout << "\n== Subsonic：上游错误也走信封 ==\n";
  const std::string plain_entity = requireEnv(fixture::kEnvTrackPlainEntity);
  const std::string plain_ref = requireEnv(fixture::kEnvTrackPlainRef);
  control(cfg, plain_entity, "{\"status\":500}");
  const Response upstream =
      get(cfg, cfg.subsonic_port, "/rest/stream?id=" + urlEncodeRef(plain_ref));
  check(upstream.status == 200,
        "上游 500 仍回 HTTP 200（实际 " + std::to_string(upstream.status) + "）");
  const Json::Value upstream_env = parse(upstream.body);
  check(upstream_env.isMember("subsonic-response") &&
            upstream_env["subsonic-response"]["status"].asString() == "failed",
        "上游 500 走 subsonic-response 信封（实际 " + upstream.body + "）");
  resetStorage(cfg);

  std::cout << "\n== Subsonic：歌单封面 ==\n";
  const std::string netease_playlist_ref =
      "netease-main:playlist:" + fixture::kNeteasePlaylistId;
  const Response playlist_cover = get(
      cfg, cfg.subsonic_port,
      "/rest/getCoverArt?id=" + urlEncodeRef(netease_playlist_ref));
  check(playlist_cover.status == 200,
        "getCoverArt(网易云歌单) -> 200（实际 " +
            std::to_string(playlist_cover.status) + "）");
  check(playlist_cover.body.size() ==
            static_cast<std::size_t>(fixture::kNeteasePlaylistCoverSize),
        "网易云歌单封面字节数 = " +
            std::to_string(fixture::kNeteasePlaylistCoverSize) + "（实际 " +
            std::to_string(playlist_cover.body.size()) + "）");
  check(playlist_cover.body.size() >= 2 &&
            static_cast<unsigned char>(playlist_cover.body[0]) == 0xFF &&
            static_cast<unsigned char>(playlist_cover.body[1]) == 0xD8,
        "网易云歌单封面含 JPEG magic");

  // 歌单封面已并入通用路径：size 会拼进上游 URL；fake 不解析 param，
  // 所以字节仍是原图，用来确认并入后没有改变取图通路。
  const Response playlist_sized = get(
      cfg, cfg.subsonic_port,
      "/rest/getCoverArt?id=" + urlEncodeRef(netease_playlist_ref) +
          "&size=64");
  check(playlist_sized.status == 200 &&
            playlist_sized.body.size() ==
                static_cast<std::size_t>(fixture::kNeteasePlaylistCoverSize),
        "歌单封面 size 走上游 param，fake 仍回原图（实际 " +
            std::to_string(playlist_sized.body.size()) + " 字节）");

  // getPlaylist / getPlaylists 的 coverArt 必须与 id 同串。
  const Response netease_playlist =
      get(cfg, cfg.subsonic_port,
          "/rest/getPlaylist?id=" + urlEncodeRef(netease_playlist_ref));
  check(netease_playlist.status == 200,
        "getPlaylist(网易云歌单) -> 200（实际 " +
            std::to_string(netease_playlist.status) + "）");
  const Json::Value netease_node = parse(netease_playlist.body);
  const Json::Value &netease_pl =
      netease_node["subsonic-response"]["playlist"];
  check(netease_pl.isObject() && netease_pl["id"].asString() ==
                                     netease_playlist_ref,
        "网易云歌单 id 与引用一致（实际 " + netease_pl["id"].asString() + "）");
  check(netease_pl.isObject() &&
            netease_pl["coverArt"].asString() == netease_playlist_ref,
        "网易云歌单 coverArt 与 id 同串（实际 " +
            netease_pl["coverArt"].asString() + "）");

  // 本地歌单：coverArt 照填，但取图是 NotFound 信封；不能跨库替换成网易云图。
  const Response created =
      test_http::httpRequest(cfg.host, cfg.port, "POST", "/api/playlists",
                             "{\"name\":\"" + std::string(fixture::kPrefix) +
                                 " Subsonic Cover\"}");
  std::string local_playlist_id;
  const Json::Value created_json = parse(created.body);
  if (created_json.isObject() && created_json.isMember("id")) {
    local_playlist_id = created_json["id"].asString();
  }
  check(!local_playlist_id.empty(), "创建本地封面测试歌单");
  const std::string local_playlist_ref =
      ":playlist:" + local_playlist_id;
  if (!local_playlist_id.empty()) {
    const Response playlists =
        get(cfg, cfg.subsonic_port, "/rest/getPlaylists");
    const Json::Value playlists_node = parse(playlists.body);
    bool found = false;
    bool cover_matches = false;
    const Json::Value &list =
        playlists_node["subsonic-response"]["playlists"]["playlist"];
    if (list.isArray()) {
      for (const auto &item : list) {
        if (item["id"].asString() == local_playlist_ref) {
          found = true;
          cover_matches =
              item["coverArt"].asString() == local_playlist_ref;
        }
      }
    }
    check(found, "getPlaylists 含本地歌单");
    check(cover_matches, "getPlaylists 本地歌单 coverArt 与 id 同串");

    const Response local_cover =
        get(cfg, cfg.subsonic_port,
            "/rest/getCoverArt?id=" + urlEncodeRef(local_playlist_ref));
    check(local_cover.status == 200,
          "本地歌单 getCoverArt 仍回 HTTP 200（实际 " +
              std::to_string(local_cover.status) + "）");
    const Json::Value local_env = parse(local_cover.body);
    check(local_env.isMember("subsonic-response") &&
              local_env["subsonic-response"]["status"].asString() == "failed",
          "本地歌单 getCoverArt 走 subsonic-response 信封");
    check(local_env["subsonic-response"]["error"]["code"].asInt() == 70,
          "本地歌单 getCoverArt -> code 70（实际 " +
              std::to_string(
                  local_env["subsonic-response"]["error"]["code"].asInt()) +
              "）");

    test_http::httpRequest(cfg.host, cfg.port, "DELETE",
                           "/api/playlists/" + local_playlist_id);
  }

  std::cout << "\n== Subsonic：写歌单 ==\n";
  const std::string write_role_ref = requireEnv(fixture::kEnvTrackRoleRef);
  const std::string write_plain_ref = requireEnv(fixture::kEnvTrackPlainRef);
  const std::string create_name =
      std::string(fixture::kPrefix) + "SubsonicWrite";
  const std::string create_path =
      "/rest/createPlaylist?name=" + create_name +
      "&songId=" + urlEncodeRef(write_role_ref);
  const Response created_subsonic = test_http::httpRequest(
      cfg.host, cfg.subsonic_port, "POST", create_path);
  const Json::Value created_subsonic_env = parse(created_subsonic.body);
  check(created_subsonic_env["subsonic-response"]["status"].asString() ==
            "ok",
        "createPlaylist -> ok（实际 " + created_subsonic.body + "）");

  std::string write_ref;
  {
    const Response playlist_list =
        get(cfg, cfg.subsonic_port, "/rest/getPlaylists");
    const Json::Value playlist_list_env = parse(playlist_list.body);
    const Json::Value &items =
        playlist_list_env["subsonic-response"]["playlists"]["playlist"];
    if (items.isArray()) {
      for (const auto &item : items) {
        if (item["name"].asString() == create_name) {
          write_ref = item["id"].asString();
        }
      }
    }
  }
  check(!write_ref.empty(), "createPlaylist 后能在 getPlaylists 找到新歌单");

  if (!write_ref.empty()) {
    const Response first =
        get(cfg, cfg.subsonic_port,
            "/rest/getPlaylist?id=" + urlEncodeRef(write_ref));
    const Json::Value first_env = parse(first.body);
    const Json::Value &first_pl = first_env["subsonic-response"]["playlist"];
    check(first_pl["entry"].isArray() && first_pl["entry"].size() == 1 &&
              first_pl["entry"][0]["id"].asString() == write_role_ref,
          "createPlaylist 写入的曲目顺序正确");

    const std::string renamed =
        std::string(fixture::kPrefix) + "SubsonicRenamed";
    const Response updated = test_http::httpRequest(
        cfg.host, cfg.subsonic_port, "POST",
        "/rest/updatePlaylist?playlistId=" + urlEncodeRef(write_ref) +
            "&name=" + renamed + "&comment=hello&songIdToAdd=" +
            urlEncodeRef(write_plain_ref));
    check(parse(updated.body)["subsonic-response"]["status"].asString() ==
              "ok",
          "updatePlaylist(改名+加曲) -> ok（实际 " + updated.body + "）");

    const Response after_add =
        get(cfg, cfg.subsonic_port,
            "/rest/getPlaylist?id=" + urlEncodeRef(write_ref));
    const Json::Value after_add_env = parse(after_add.body);
    const Json::Value &after_add_pl =
        after_add_env["subsonic-response"]["playlist"];
    check(after_add_pl["name"].asString() == renamed &&
              after_add_pl["entry"].size() == 2 &&
              after_add_pl["entry"][1]["id"].asString() == write_plain_ref,
          "updatePlaylist 后名称与追加顺序正确");

    const Response removed = test_http::httpRequest(
        cfg.host, cfg.subsonic_port, "POST",
        "/rest/updatePlaylist?playlistId=" + urlEncodeRef(write_ref) +
            "&songIndexToRemove=0");
    check(parse(removed.body)["subsonic-response"]["status"].asString() ==
              "ok",
          "updatePlaylist(删索引 0) -> ok（实际 " + removed.body + "）");

    const Response after_remove =
        get(cfg, cfg.subsonic_port,
            "/rest/getPlaylist?id=" + urlEncodeRef(write_ref));
    const Json::Value after_remove_env = parse(after_remove.body);
    const Json::Value &after_remove_pl =
        after_remove_env["subsonic-response"]["playlist"];
    check(after_remove_pl["entry"].size() == 1 &&
              after_remove_pl["entry"][0]["id"].asString() == write_plain_ref,
          "updatePlaylist 按 0-based 索引删除正确");

    const Response deleted = test_http::httpRequest(
        cfg.host, cfg.subsonic_port, "POST",
        "/rest/deletePlaylist?playlistId=" + urlEncodeRef(write_ref));
    check(parse(deleted.body)["subsonic-response"]["status"].asString() ==
              "ok",
          "deletePlaylist -> ok（实际 " + deleted.body + "）");

    const Response gone =
        get(cfg, cfg.subsonic_port,
            "/rest/getPlaylist?id=" + urlEncodeRef(write_ref));
    check(parse(gone.body)["subsonic-response"]["error"]["code"].asInt() ==
              70,
          "deletePlaylist 后 getPlaylist -> code 70");
  }

  // 网易云库内歌单：PlaylistDirectory 组合更新 + Subsonic 接入。
  {
    const std::string netease_ref = "netease-main:playlist:8999";
    const std::string netease_track = "netease-main:track:103";

    const Response initial =
        get(cfg, cfg.subsonic_port,
            "/rest/getPlaylist?id=" + urlEncodeRef(netease_ref));
    const Json::Value initial_pl =
        parse(initial.body)["subsonic-response"]["playlist"];
    check(initial_pl["name"].asString() == "fixture update playlist",
          "Netease getPlaylist 初始名称正确（实际 " +
              initial_pl["name"].asString() + "）");
    check(initial_pl["comment"].asString() == "fixture update description",
          "Netease getPlaylist 初始描述正确");
    check(initial_pl["entry"].size() == 2 &&
              initial_pl["entry"][0]["id"].asString() ==
                  "netease-main:track:101" &&
              initial_pl["entry"][1]["id"].asString() ==
                  "netease-main:track:102",
          "Netease getPlaylist 初始曲目正确");

    const std::string renamed = "netease update renamed";
    const Response rename_resp = test_http::httpRequest(
        cfg.host, cfg.subsonic_port, "POST",
        "/rest/createPlaylist?playlistId=" + urlEncodeRef(netease_ref) +
            "&name=" + urlEncodeRef(renamed));
    check(parse(rename_resp.body)["subsonic-response"]["status"].asString() ==
              "ok",
          "Netease createPlaylist(playlistId+name) -> ok（实际 " +
              rename_resp.body + "）");

    const Response after_rename =
        get(cfg, cfg.subsonic_port,
            "/rest/getPlaylist?id=" + urlEncodeRef(netease_ref));
    const Json::Value after_rename_pl =
        parse(after_rename.body)["subsonic-response"]["playlist"];
    check(after_rename_pl["name"].asString() == renamed,
          "Netease createPlaylist 改名生效（实际 " +
              after_rename_pl["name"].asString() + "）");

    // songId 是整体替换语义：库内 writer 不支持，必须在任何修改前拒绝。
    const Response replace_resp = test_http::httpRequest(
        cfg.host, cfg.subsonic_port, "POST",
        "/rest/createPlaylist?playlistId=" + urlEncodeRef(netease_ref) +
            "&songId=" + urlEncodeRef(netease_track));
    const Json::Value replace_env = parse(replace_resp.body);
    check(replace_env["subsonic-response"]["status"].asString() == "failed",
          "Netease createPlaylist(songId) 被拒绝（实际 " + replace_resp.body +
              "）");
    check(replace_env["subsonic-response"]["error"]["code"].asInt() == 30,
          "Netease songId 整体替换 -> Subsonic code 30");

    const Response after_replace =
        get(cfg, cfg.subsonic_port,
            "/rest/getPlaylist?id=" + urlEncodeRef(netease_ref));
    const Json::Value after_replace_pl =
        parse(after_replace.body)["subsonic-response"]["playlist"];
    check(after_replace_pl["name"].asString() == renamed &&
              after_replace_pl["entry"].size() == 2,
          "Netease songId 被拒后名字与曲目未变");

    const std::string updated_name = "netease update final";
    const std::string updated_comment = "updated comment";
    const Response update_resp = test_http::httpRequest(
        cfg.host, cfg.subsonic_port, "POST",
        "/rest/updatePlaylist?playlistId=" + urlEncodeRef(netease_ref) +
            "&name=" + urlEncodeRef(updated_name) +
            "&comment=" + urlEncodeRef(updated_comment) +
            "&songIdToAdd=" + urlEncodeRef(netease_track) +
            "&songIndexToRemove=0");
    check(parse(update_resp.body)["subsonic-response"]["status"].asString() ==
              "ok",
          "Netease updatePlaylist(删0+加曲+改名+描述) -> ok（实际 " +
              update_resp.body + "）");

    const Response after_update =
        get(cfg, cfg.subsonic_port,
            "/rest/getPlaylist?id=" + urlEncodeRef(netease_ref));
    const Json::Value after_update_pl =
        parse(after_update.body)["subsonic-response"]["playlist"];
    check(after_update_pl["name"].asString() == updated_name,
          "Netease updatePlaylist 改名生效");
    check(after_update_pl["comment"].asString() == updated_comment,
          "Netease updatePlaylist 描述生效");
    check(after_update_pl["entry"].size() == 2 &&
              after_update_pl["entry"][0]["id"].asString() ==
                  "netease-main:track:102" &&
              after_update_pl["entry"][1]["id"].asString() == netease_track,
          "Netease updatePlaylist 删除索引 0 并追加顺序正确");

    const Response clear_desc = test_http::httpRequest(
        cfg.host, cfg.subsonic_port, "POST",
        "/rest/updatePlaylist?playlistId=" + urlEncodeRef(netease_ref) +
            "&comment=");
    check(parse(clear_desc.body)["subsonic-response"]["status"].asString() ==
              "ok",
          "Netease updatePlaylist(comment=) -> ok（实际 " + clear_desc.body +
              "）");
    const Response after_clear =
        get(cfg, cfg.subsonic_port,
            "/rest/getPlaylist?id=" + urlEncodeRef(netease_ref));
    const Json::Value after_clear_pl =
        parse(after_clear.body)["subsonic-response"]["playlist"];
    check(!after_clear_pl.isMember("comment") ||
              after_clear_pl["comment"].asString().empty(),
          "Netease comment= 清空描述");
  }

  const Response bad_song = test_http::httpRequest(
      cfg.host, cfg.subsonic_port, "POST",
      "/rest/createPlaylist?name=" + std::string(fixture::kPrefix) +
          "BadSong&songId=not-a-ref");
  check(parse(bad_song.body)["subsonic-response"]["error"]["code"].asInt() ==
            70,
        "createPlaylist 未知 songId -> code 70");

  const Response missing_playlist = test_http::httpRequest(
      cfg.host, cfg.subsonic_port, "POST",
      "/rest/deletePlaylist?playlistId=:playlist:00000000000000000000000000000000");
  check(
      parse(missing_playlist.body)["subsonic-response"]["error"]["code"]
              .asInt() == 70,
      "deletePlaylist 未知歌单 -> code 70");

  // 非法 id：handler 内直接挡下，仍是 HTTP 200 + error 70 信封。
  const Response bad_cover =
      get(cfg, cfg.subsonic_port, "/rest/getCoverArt?id=not-a-ref");
  check(bad_cover.status == 200,
        "非法 getCoverArt id -> HTTP 200（实际 " +
            std::to_string(bad_cover.status) + "）");
  const Json::Value bad_cover_env = parse(bad_cover.body);
  check(bad_cover_env.isMember("subsonic-response") &&
            bad_cover_env["subsonic-response"]["status"].asString() ==
                "failed",
        "非法 getCoverArt id 走 subsonic-response 信封");
  check(bad_cover_env["subsonic-response"]["error"]["code"].asInt() == 70,
        "非法 getCoverArt id -> code 70（实际 " +
            std::to_string(
                bad_cover_env["subsonic-response"]["error"]["code"].asInt()) +
            "）");
}

void runJellyfin(const Config &cfg) {
  const std::string track_ref = requireEnv(fixture::kEnvTrackRoleRef);
  const std::string album_ref = requireEnv(fixture::kEnvAlbumRef);
  const std::string unlinked_ref = requireEnv(fixture::kEnvTrackUnlinkedNullRef);
  const std::string total = std::to_string(fixture::kSizeBytes);

  std::cout << "\n== Jellyfin：字节出口与原生一致 ==\n";
  const std::string stream_path = "/Audio/" + track_ref + "/stream";
  checkChunkedStream(get(cfg, cfg.jf_port, stream_path), "GET /Audio/.../stream",
                     fixture::kSizeBytes);

  const Response head_res = head(cfg, cfg.jf_port, stream_path);
  check(head_res.status == 200,
        "HEAD /Audio/.../stream -> 200（实际 " +
            std::to_string(head_res.status) + "）");
  check(head_res.body.empty(), "HEAD /Audio 无 body");
  check(head_res.header("content-length") == total,
        "HEAD /Audio Content-Length = " + total + "（实际 " +
            head_res.header("content-length") + "）");

  checkRangeStream(
      get(cfg, cfg.jf_port, stream_path, {"Range: bytes=0-1023"}),
      "GET /Audio(Range)", 1024, total);

  // /Items/<id>/Download 与 /File 同样走 push。
  const std::string download_path = "/Items/" + track_ref + "/Download";
  checkRangeStream(
      get(cfg, cfg.jf_port, download_path, {"Range: bytes=0-255"}),
      "GET /Items/.../Download(Range)", 256, total);

  std::cout << "\n== Jellyfin：错误体用 ProblemDetails ==\n";
  const Response not_found =
      get(cfg, cfg.jf_port, "/Audio/" + unlinked_ref + "/stream");
  check(not_found.status == 404,
        "取流失败 -> 404（实际 " + std::to_string(not_found.status) + "）");
  check(not_found.header("content-type").find("json") != std::string::npos,
        "错误体是 JSON（实际 " + not_found.header("content-type") + "）");
  const Json::Value problem = parse(not_found.body);
  check(problem.isObject() && problem.isMember("status"),
        "错误体符合 ProblemDetails（带 status 字段，实际 " + not_found.body +
            "）");
  check(problem.isObject() && problem["status"].asInt() == 404,
        "ProblemDetails.status = 404（实际 " +
            std::to_string(problem["status"].asInt()) + "）");
  check(problem.isObject() && problem.isMember("title"),
        "ProblemDetails 带 title");
  check(problem.isObject() && !problem.isMember("error"),
        "错误体不是原生 /api 的 {\"error\":...} 形态");

  // 不存在的引用在 handler 内就被挡下，不进 worker。
  const Response bad_ref =
      get(cfg, cfg.jf_port, "/Audio/not-a-ref/stream");
  check(bad_ref.status == 404,
        "未知引用 -> 404（实际 " + std::to_string(bad_ref.status) + "）");

  std::cout << "\n== Jellyfin：封面 ==\n";
  const std::string cover_path = "/Items/" + album_ref + "/Images/Primary";
  const Response cover = get(cfg, cfg.jf_port, cover_path);
  check(cover.status == 200,
        "GET /Items/.../Images/Primary -> 200（实际 " +
            std::to_string(cover.status) + "）");
  check(cover.body.size() >= 2 &&
            static_cast<unsigned char>(cover.body[0]) == 0xFF &&
            static_cast<unsigned char>(cover.body[1]) == 0xD8,
        "封面字节含 JPEG magic");
  check(!cover.header("etag").empty(), "封面带 ETag");

  std::cout << "\n== Jellyfin：上游错误 -> ProblemDetails ==\n";
  const std::string plain_entity = requireEnv(fixture::kEnvTrackPlainEntity);
  const std::string plain_ref = requireEnv(fixture::kEnvTrackPlainRef);
  control(cfg, plain_entity, "{\"status\":500}");
  const Response upstream =
      get(cfg, cfg.jf_port, "/Audio/" + plain_ref + "/stream");
  check(upstream.status == 503,
        "上游 500 -> 503（实际 " + std::to_string(upstream.status) + "）");
  const Json::Value upstream_problem = parse(upstream.body);
  check(upstream_problem.isObject() && upstream_problem["status"].asInt() == 503,
        "上游错误体是 ProblemDetails(status=503)（实际 " + upstream.body + "）");
  resetStorage(cfg);
}

} // namespace

int main(int argc, char **argv) {
  Config cfg;
  if (argc > 1) {
    cfg.host = argv[1];
  }
  if (argc > 2) {
    cfg.port = std::atoi(argv[2]);
  }
  if (argc > 3) {
    cfg.jf_port = std::atoi(argv[3]);
  }
  if (argc > 4) {
    cfg.subsonic_port = std::atoi(argv[4]);
  }
  if (argc > 5) {
    cfg.storage_port = std::atoi(argv[5]);
  }
  (void)cfg.port;

  runSubsonic(cfg);
  runJellyfin(cfg);

  std::cout << "\n结果: PASS=" << g_pass << " FAIL=" << g_fail << "\n";
  return g_fail == 0 ? 0 : 1;
}
