// 测试用网易云 API：只实现 musicd 真正会打到的那几个端点。
//
//   build/bin/test/fake_netease          # 自动选空闲端口
//
// 端点：
//   GET /login/status        已登录、VIP 会员（让库健康、member_active 为真）
//   GET /song/detail?ids=    曲目元数据；版权不可用的曲目 fee=4
//   GET /song/url/v1?id=     播放地址；版权不可用返回空 data
//   GET|HEAD /audio/{id}     音频字节（按 id 给不同长度，避开本地 wav 的 1 MiB）
//
// 未实现的路径回 404，并把方法+路径打到 stderr：漏端点要能被测试发现。
// 端口由内核分配后打印 "listening <port>"，harness 据此拿到端口。

#include "fixture_ids.h"

#include <drogon/drogon.h>

#include <json/json.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace {

// 找一个空闲端口：bind 到 0 让内核选，拿到端口后立刻释放。
// Drogon 的 addListener 不接受 0，只能这样探。
std::uint16_t freePort() {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    std::cerr << "[fake_netease] socket() failed" << std::endl;
    std::exit(1);
  }
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  if (::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
    std::cerr << "[fake_netease] bind() failed" << std::endl;
    ::close(fd);
    std::exit(1);
  }
  socklen_t len = sizeof(addr);
  if (::getsockname(fd, reinterpret_cast<sockaddr *>(&addr), &len) != 0) {
    std::cerr << "[fake_netease] getsockname() failed" << std::endl;
    ::close(fd);
    std::exit(1);
  }
  ::close(fd);
  return ::ntohs(addr.sin_port);
}

drogon::HttpResponsePtr jsonResponse(const std::string &body) {
  auto resp = drogon::HttpResponse::newHttpResponse();
  resp->setStatusCode(drogon::k200OK);
  resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
  resp->setBody(body);
  return resp;
}

drogon::HttpResponsePtr notFound(const std::string &method,
                                 const std::string &path) {
  std::cerr << "[fake_netease] unhandled " << method << " " << path
            << std::endl;
  auto resp = drogon::HttpResponse::newHttpResponse();
  resp->setStatusCode(drogon::k404NotFound);
  resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
  resp->setBody(R"({"code":404,"msg":"unhandled endpoint"})");
  return resp;
}

// 每个端点的命中次数，让集成测试能证明「缓存命中时没有打到上游」。
std::mutex g_count_mu;
std::map<std::string, int> g_counts;

// 写歌单用的内存状态：写端点会修改它，detail/track/all 读它。
struct StoredPlaylist {
  std::int64_t id{0};
  std::string name;
  std::string description;
  std::vector<std::int64_t> track_ids;
};

std::mutex g_state_mu;
std::map<std::int64_t, StoredPlaylist> g_playlists;
// 新建过的 id 即使被删除也要继续按动态歌单返回 404，不能落回夹具分支。
std::set<std::int64_t> g_dynamic_playlist_ids;
std::int64_t g_next_playlist_id = 9000;
int g_write_with_cookie = 0;
int g_write_without_cookie = 0;

void countRequest(const std::string &path) {
  std::lock_guard<std::mutex> lock(g_count_mu);
  ++g_counts[path];
}

// 写请求必须带 cookie；这里只记录，不主动拒绝，便于客户端单测模拟
// “没带 cookie 也发出去”这种错误路径。
void countWriteCookie(const drogon::HttpRequestPtr &req) {
  const bool has_cookie = !req->getParameter("cookie").empty();
  std::lock_guard<std::mutex> lock(g_state_mu);
  if (has_cookie) {
    ++g_write_with_cookie;
  } else {
    ++g_write_without_cookie;
  }
}

std::string countsJson() {
  Json::Value paths(Json::objectValue);
  {
    std::lock_guard<std::mutex> lock(g_count_mu);
    for (const auto &entry : g_counts) {
      paths[entry.first] = entry.second;
    }
  }
  Json::Value writes(Json::objectValue);
  {
    std::lock_guard<std::mutex> lock(g_state_mu);
    writes["with_cookie"] = g_write_with_cookie;
    writes["without_cookie"] = g_write_without_cookie;
  }
  Json::Value root;
  root["paths"] = std::move(paths);
  root["writes"] = std::move(writes);
  Json::StreamWriterBuilder writer;
  writer["indentation"] = "";
  return Json::writeString(writer, root);
}

std::int64_t parseInt64(const std::string &text) {
  try {
    return std::stoll(text);
  } catch (...) {
    return 0;
  }
}

std::vector<std::int64_t> parseTrackIds(const std::string &text) {
  std::vector<std::int64_t> ids;
  std::size_t begin = 0;
  while (begin <= text.size()) {
    const std::size_t comma = text.find(',', begin);
    const std::string part =
        text.substr(begin, comma == std::string::npos ? std::string::npos
                                                      : comma - begin);
    if (!part.empty()) {
      try {
        ids.push_back(std::stoll(part));
      } catch (...) {
        // 非法 id 交给客户端/上层报错；夹具只忽略。
      }
    }
    if (comma == std::string::npos) {
      break;
    }
    begin = comma + 1;
  }
  return ids;
}

Json::Value songJson(std::int64_t id, int index) {
  Json::Value song;
  song["id"] = static_cast<Json::Int64>(id);
  song["name"] = "fixture song " + std::to_string(id);
  song["dt"] = 210000;
  song["fee"] = 0;
  song["no"] = index + 1;
  song["ar"] = Json::Value(Json::arrayValue);
  song["al"] = Json::Value(Json::objectValue);
  song["alia"] = Json::Value(Json::arrayValue);
  return song;
}

bool isBlockedSong(const std::string &song_id) {
  return song_id == fixture::kNeteaseBlockedSongId;
}

// 不同 song id 给不同长度与内容，避免测试分不清拿到的是哪一份。
bool isEntitySong(const std::string &song_id) {
  return song_id == fixture::kNeteaseEntitySongId;
}

std::int64_t audioSizeOf(const std::string &song_id) {
  return isEntitySong(song_id) ? fixture::kNeteaseEntityAudioSize
                               : fixture::kNeteaseAudioSize;
}

std::string audioBytesOf(const std::string &song_id) {
  return isEntitySong(song_id) ? fixture::kNeteaseEntityAudioBytes()
                               : fixture::kNeteaseAudioBytes();
}

// /song/detail 的 ids 是逗号分隔；批量读取会一次传多个 id。
std::vector<std::string> splitIds(const std::string &ids) {
  std::vector<std::string> out;
  std::size_t start = 0;
  while (start <= ids.size()) {
    const std::size_t comma = ids.find(',', start);
    const std::size_t end = comma == std::string::npos ? ids.size() : comma;
    if (end > start) {
      out.push_back(ids.substr(start, end - start));
    }
    if (comma == std::string::npos) {
      break;
    }
    start = comma + 1;
  }
  return out;
}

} // namespace

int main() {
  const std::uint16_t port = freePort();
  const std::string base = "http://127.0.0.1:" + std::to_string(port);

  // Subsonic 歌单更新用例的预置歌单：两首曲目，可改名/改描述/加曲/删曲。
  {
    std::lock_guard<std::mutex> lock(g_state_mu);
    StoredPlaylist seeded;
    seeded.id = 8999;
    seeded.name = "fixture update playlist";
    seeded.description = "fixture update description";
    seeded.track_ids = {101, 102};
    g_playlists.emplace(seeded.id, std::move(seeded));
    g_dynamic_playlist_ids.insert(8999);
  }

  auto &app = drogon::app();
  app.addListener("127.0.0.1", port);
  app.setThreadNum(2);

  app.registerHandler(
      "/login/status",
      [](const drogon::HttpRequestPtr &,
         std::function<void(const drogon::HttpResponsePtr &)> &&callback) {
        callback(jsonResponse(
            R"({"data":{"code":200,"account":{"id":17688534379,"vipType":12},"profile":{"nickname":"fixture"}}})"));
      },
      {drogon::Get});

  app.registerHandler(
      "/song/detail",
      [](const drogon::HttpRequestPtr &req,
         std::function<void(const drogon::HttpResponsePtr &)> &&callback) {
        const std::vector<std::string> song_ids =
            splitIds(req->getParameter("ids"));
        if (song_ids.empty()) {
          callback(jsonResponse(R"({"code":200,"songs":[]})"));
          return;
        }
        Json::Value root;
        root["code"] = 200;
        root["songs"] = Json::Value(Json::arrayValue);
        for (const std::string &song_id : song_ids) {
          Json::Value song;
          song["id"] = static_cast<Json::Int64>(std::atoll(song_id.c_str()));
          song["name"] = "fixture song " + song_id;
          song["dt"] = 210000;
          song["fee"] = isBlockedSong(song_id) ? 4 : 0;
          song["no"] = 1;
          song["ar"] = Json::Value(Json::arrayValue);
          song["al"] = Json::Value(Json::objectValue);
          song["alia"] = Json::Value(Json::arrayValue);
          root["songs"].append(song);
        }
        Json::StreamWriterBuilder writer;
        writer["indentation"] = "";
        callback(jsonResponse(Json::writeString(writer, root)));
      },
      {drogon::Get});

  app.registerHandler(
      "/song/url/v1",
      [&base](const drogon::HttpRequestPtr &req,
              std::function<void(const drogon::HttpResponsePtr &)> &&callback) {
        const std::string song_id = req->getParameter("id");
        if (song_id.empty() || isBlockedSong(song_id)) {
          // 版权不可用：url 为空，客户端据此判 PermissionDenied。
          callback(jsonResponse(R"({"code":200,"data":[]})"));
          return;
        }
        Json::Value entry;
        entry["id"] = static_cast<Json::Int64>(std::atoll(song_id.c_str()));
        entry["url"] = base + "/audio/" + song_id;
        entry["type"] = "mp3";
        entry["br"] = 320000;
        entry["size"] = static_cast<Json::Int64>(audioSizeOf(song_id));
        entry["sr"] = 44100;
        entry["level"] = "exhigh";
        entry["expi"] = 3600;
        entry["fee"] = 0;
        entry["code"] = 200;
        entry["time"] = 210000;
        Json::Value root;
        root["code"] = 200;
        root["data"] = Json::Value(Json::arrayValue);
        root["data"].append(entry);
        Json::StreamWriterBuilder writer;
        writer["indentation"] = "";
        callback(jsonResponse(Json::writeString(writer, root)));
      },
      {drogon::Get});

  app.registerHandler(
      "/user/playlist",
      [](const drogon::HttpRequestPtr &,
         std::function<void(const drogon::HttpResponsePtr &)> &&callback) {
        // 列表页需要至少一条用户歌单，单源列表接口才有可验证的数据。
        Json::Value playlist;
        playlist["id"] = static_cast<Json::Int64>(
            std::atoll(fixture::kNeteasePlaylistId.c_str()));
        playlist["name"] = "fixture user playlist";
        playlist["trackCount"] = 0;
        Json::Value root;
        root["code"] = 200;
        root["more"] = false;
        root["playlist"] = Json::Value(Json::arrayValue);
        root["playlist"].append(std::move(playlist));
        Json::StreamWriterBuilder writer;
        writer["indentation"] = "";
        callback(jsonResponse(Json::writeString(writer, root)));
      },
      {drogon::Get});

  app.registerHandler(
      "/playlist/detail",
      [&base](const drogon::HttpRequestPtr &req,
              std::function<void(const drogon::HttpResponsePtr &)> &&callback) {
        countRequest("/playlist/detail");
        const std::string playlist_id = req->getParameter("id");
        const std::int64_t numeric_id = parseInt64(playlist_id);

        Json::Value root;
        if (playlist_id == fixture::kNeteasePlaylistFailId) {
          // 失败歌单（kNeteasePlaylistFailId）：平台错误码，映射
          // ProviderUnavailable。
          root["code"] = 502;
          root["msg"] = "fixture playlist detail failure";
        } else {
          std::lock_guard<std::mutex> lock(g_state_mu);
          const auto it = g_playlists.find(numeric_id);
          if (it != g_playlists.end()) {
            // 新建歌单：从写端点维护的状态里读。
            const StoredPlaylist &stored = it->second;
            Json::Value playlist;
            playlist["id"] = static_cast<Json::Int64>(stored.id);
            playlist["name"] = stored.name;
            playlist["description"] = stored.description;
            playlist["trackCount"] =
                static_cast<Json::UInt64>(stored.track_ids.size());
            playlist["coverImgUrl"] = "";
            playlist["creator"]["nickname"] = "fixture";
            root["code"] = 200;
            root["playlist"] = std::move(playlist);
          } else if (g_dynamic_playlist_ids.count(numeric_id) != 0) {
            // 新建过但已删除：返回平台 404。
            root["code"] = 404;
            root["msg"] = "歌单不存在";
          } else {
            // 既有夹具歌单：保持原行为，避免影响封面缓存测试。
            Json::Value playlist;
            playlist["id"] = static_cast<Json::Int64>(numeric_id);
            playlist["name"] = "fixture playlist " + playlist_id;
            playlist["trackCount"] = 0;
            if (playlist_id == fixture::kNeteasePlaylistId) {
              playlist["coverImgUrl"] =
                  base + "/playlist/cover/" + playlist_id;
            }
            // 无封面歌单（kNeteasePlaylistNoCoverId）：不填 coverImgUrl。
            root["code"] = 200;
            root["playlist"] = std::move(playlist);
          }
        }
        Json::StreamWriterBuilder writer;
        writer["indentation"] = "";
        callback(jsonResponse(Json::writeString(writer, root)));
      },
      {drogon::Get});

  app.registerHandler(
      "/playlist/track/all",
      [](const drogon::HttpRequestPtr &req,
         std::function<void(const drogon::HttpResponsePtr &)> &&callback) {
        countRequest("/playlist/track/all");
        const std::int64_t playlist_id = parseInt64(req->getParameter("id"));

        std::int64_t offset = parseInt64(req->getParameter("offset"));
        std::int64_t limit = parseInt64(req->getParameter("limit"));
        if (offset < 0) {
          offset = 0;
        }
        if (limit <= 0) {
          limit = 500;
        }

        bool dynamic = false;
        bool deleted = false;
        std::vector<std::int64_t> ids;
        {
          std::lock_guard<std::mutex> lock(g_state_mu);
          const auto it = g_playlists.find(playlist_id);
          if (it != g_playlists.end()) {
            dynamic = true;
            ids = it->second.track_ids;
          } else if (g_dynamic_playlist_ids.count(playlist_id) != 0) {
            deleted = true;
          }
        }

        Json::Value root;
        if (deleted) {
          root["code"] = 404;
          root["msg"] = "歌单不存在";
        } else {
          // 既有夹具歌单 trackCount=0；动态歌单按状态返回。
          root["code"] = 200;
          root["songs"] = Json::Value(Json::arrayValue);
          if (dynamic) {
            const std::size_t begin = static_cast<std::size_t>(offset);
            const std::size_t end = std::min(
                ids.size(), begin + static_cast<std::size_t>(limit));
            if (begin < ids.size()) {
              for (std::size_t i = begin; i < end; ++i) {
                root["songs"].append(
                    songJson(ids[i], static_cast<int>(i)));
              }
            }
          }
        }
        Json::StreamWriterBuilder writer;
        writer["indentation"] = "";
        callback(jsonResponse(Json::writeString(writer, root)));
      },
      {drogon::Get});

  app.registerHandler(
      "/playlist/create",
      [](const drogon::HttpRequestPtr &req,
         std::function<void(const drogon::HttpResponsePtr &)> &&callback) {
        countRequest("/playlist/create");
        countWriteCookie(req);
        const std::string name = req->getParameter("name");
        if (name.empty()) {
          callback(jsonResponse(R"({"code":400,"message":"请求参数错误"})"));
          return;
        }
        std::int64_t id = 0;
        {
          std::lock_guard<std::mutex> lock(g_state_mu);
          id = g_next_playlist_id++;
          g_dynamic_playlist_ids.insert(id);
          StoredPlaylist playlist;
          playlist.id = id;
          playlist.name = name;
          g_playlists.emplace(id, std::move(playlist));
        }
        Json::Value root;
        root["code"] = 200;
        root["id"] = static_cast<Json::Int64>(id);
        Json::StreamWriterBuilder writer;
        writer["indentation"] = "";
        callback(jsonResponse(Json::writeString(writer, root)));
      },
      {drogon::Get});

  app.registerHandler(
      "/playlist/delete",
      [](const drogon::HttpRequestPtr &req,
         std::function<void(const drogon::HttpResponsePtr &)> &&callback) {
        countRequest("/playlist/delete");
        countWriteCookie(req);
        const std::int64_t id = parseInt64(req->getParameter("id"));
        bool found = false;
        {
          std::lock_guard<std::mutex> lock(g_state_mu);
          found = g_playlists.erase(id) > 0;
        }
        if (!found) {
          callback(jsonResponse(R"({"code":404,"message":"歌单不存在"})"));
          return;
        }
        callback(jsonResponse(R"({"code":200})"));
      },
      {drogon::Get});

  app.registerHandler(
      "/playlist/name/update",
      [](const drogon::HttpRequestPtr &req,
         std::function<void(const drogon::HttpResponsePtr &)> &&callback) {
        countRequest("/playlist/name/update");
        countWriteCookie(req);
        const std::int64_t id = parseInt64(req->getParameter("id"));
        const std::string name = req->getParameter("name");
        bool found = false;
        {
          std::lock_guard<std::mutex> lock(g_state_mu);
          const auto it = g_playlists.find(id);
          if (it != g_playlists.end()) {
            it->second.name = name;
            found = true;
          }
        }
        if (!found) {
          callback(jsonResponse(R"({"code":404,"message":"歌单不存在"})"));
          return;
        }
        callback(jsonResponse(R"({"code":200})"));
      },
      {drogon::Get});

  app.registerHandler(
      "/playlist/desc/update",
      [](const drogon::HttpRequestPtr &req,
         std::function<void(const drogon::HttpResponsePtr &)> &&callback) {
        countRequest("/playlist/desc/update");
        countWriteCookie(req);
        const std::int64_t id = parseInt64(req->getParameter("id"));
        const std::string desc = req->getParameter("desc");
        bool found = false;
        {
          std::lock_guard<std::mutex> lock(g_state_mu);
          const auto it = g_playlists.find(id);
          if (it != g_playlists.end()) {
            it->second.description = desc;
            found = true;
          }
        }
        if (!found) {
          callback(jsonResponse(R"({"code":404,"message":"歌单不存在"})"));
          return;
        }
        callback(jsonResponse(R"({"code":200})"));
      },
      {drogon::Get});

  app.registerHandler(
      "/playlist/tracks",
      [](const drogon::HttpRequestPtr &req,
         std::function<void(const drogon::HttpResponsePtr &)> &&callback) {
        countRequest("/playlist/tracks");
        countWriteCookie(req);
        const std::string op = req->getParameter("op");
        const std::int64_t id = parseInt64(req->getParameter("pid"));
        const std::vector<std::int64_t> tracks =
            parseTrackIds(req->getParameter("tracks"));
        bool found = false;
        {
          std::lock_guard<std::mutex> lock(g_state_mu);
          const auto it = g_playlists.find(id);
          if (it != g_playlists.end()) {
            found = true;
            if (op == "add") {
              it->second.track_ids.insert(it->second.track_ids.end(),
                                          tracks.begin(), tracks.end());
            } else if (op == "del") {
              auto &ids = it->second.track_ids;
              ids.erase(std::remove_if(ids.begin(), ids.end(),
                                       [&tracks](std::int64_t track_id) {
                                         return std::find(tracks.begin(),
                                                          tracks.end(),
                                                          track_id) !=
                                                tracks.end();
                                       }),
                        ids.end());
            }
          }
        }
        if (!found) {
          callback(jsonResponse(R"({"code":404,"message":"歌单不存在"})"));
          return;
        }
        if (op != "add" && op != "del") {
          callback(jsonResponse(R"({"code":400,"message":"请求参数错误"})"));
          return;
        }
        callback(jsonResponse(R"({"code":200})"));
      },
      {drogon::Get});

  app.registerHandler(
      "/playlist/cover/{1}",
      [](const drogon::HttpRequestPtr &req,
         std::function<void(const drogon::HttpResponsePtr &)> &&callback,
         const std::string &) {
        auto resp = drogon::HttpResponse::newHttpResponse();
        resp->setStatusCode(drogon::k200OK);
        resp->setContentTypeString("image/jpeg");
        // 固定 Last-Modified：封面带稳定校验值，缓存能存下 etag 供再验证。
        resp->addHeader("Last-Modified", "Wed, 21 Oct 2015 07:28:00 GMT");
        resp->setBody(fixture::kNeteasePlaylistCoverBytes());
        if (req->method() == drogon::Head) {
          resp->setBody("");
        }
        callback(resp);
      },
      {drogon::Get, drogon::Head});

  app.registerHandler(
      "/__control/stats",
      [](const drogon::HttpRequestPtr &,
         std::function<void(const drogon::HttpResponsePtr &)> &&callback) {
        callback(jsonResponse(countsJson()));
      },
      {drogon::Get});

  app.registerHandler(
      "/audio/{1}",
      [](const drogon::HttpRequestPtr &req,
         std::function<void(const drogon::HttpResponsePtr &)> &&callback,
         const std::string &id) {
        auto resp = drogon::HttpResponse::newHttpResponse();
        resp->setStatusCode(drogon::k200OK);
        resp->setContentTypeCode(drogon::CT_AUDIO_MPEG);
        // 忽略 Range：客户端接受 200，会从头发读。
        resp->setBody(audioBytesOf(id));
        if (req->method() == drogon::Head) {
          resp->setBody("");
        }
        callback(resp);
      },
      {drogon::Get, drogon::Head});

  // 兜底：没实现的路径要打到 stderr，漏端点才会被测试发现。
  // 用正则兜底而不是 "/{1}" 这类路径模板：drogon 不接受只有参数的根级模板。
  auto fallback =
      [](const drogon::HttpRequestPtr &req,
         std::function<void(const drogon::HttpResponsePtr &)> &&callback) {
        callback(notFound(req->methodString(), req->path()));
      };
  app.registerHandlerViaRegex("/.*", fallback,
                             {drogon::Get, drogon::Post, drogon::Put,
                              drogon::Delete});

  std::cout << "listening " << port << std::endl;
  app.run();
  return 0;
}