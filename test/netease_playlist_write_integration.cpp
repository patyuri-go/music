// 网易云 PlaylistWriter 的 provider 级集成测试。
//
// 直接构造真实 HTTP transport + NeteaseClient + NeteaseLibrary，打到
// fake_netease，不经过 musicd 的公开 HTTP 写路由。
//
// 用法：build/bin/test/netease_playlist_write_integration [port]
//       port 也可由 FIXTURE_NETEASE_PORT 提供。

#include "test_http.h"

#include "core/error.h"
#include "core/json_util.h"
#include "media/domain.h"
#include "media/source_ref.h"
#include "providers/netease/api/client.h"
#include "providers/netease/api/transport.h"
#include "providers/netease/netease_library.h"

#include <cstdlib>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace {

using namespace media_library;

int g_pass = 0;
int g_fail = 0;

void check(bool ok, const std::string &message) {
  if (ok) {
    ++g_pass;
    std::cout << "  PASS  " << message << "\n";
  } else {
    ++g_fail;
    std::cout << "  FAIL  " << message << "\n";
  }
}

int envPort(int argc, char **argv) {
  if (const char *value = std::getenv("FIXTURE_NETEASE_PORT");
      value != nullptr && *value != '\0') {
    return std::atoi(value);
  }
  return argc > 1 ? std::atoi(argv[1]) : 0;
}

Json::Value stats(int port) {
  const test_http::Response response =
      test_http::httpRequest("127.0.0.1", port, "GET", "/__control/stats");
  return json_util::parseOrNull(response.body);
}

int nestedInt(const Json::Value &root, const char *outer, const char *inner) {
  if (!root.isObject() || !root.isMember(outer) ||
      !root[outer].isObject() || !root[outer].isMember(inner)) {
    return 0;
  }
  return root[outer][inner].asInt();
}

TrackRef trackRef(std::int64_t id) {
  TrackRef ref;
  ref.library_id = "netease-main";
  ref.entity_type = EntityType::Track;
  ref.entity_id = std::to_string(id);
  return ref;
}

std::shared_ptr<NeteaseLibrary>
makeLibrary(const std::shared_ptr<api_enhanced::NeteaseTransport> &transport,
            const std::string &cookie) {
  api_enhanced::NeteaseClientOptions options;
  options.cookie = cookie;
  auto client =
      std::make_shared<api_enhanced::NeteaseClient>(transport, options);
  auto library = std::make_shared<NeteaseLibrary>(
      "netease-main", "Netease", client, "", nullptr, nullptr,
      std::chrono::milliseconds{0});
  library->initialize();
  return library;
}

} // namespace

int main(int argc, char **argv) {
  const int port = envPort(argc, argv);
  if (port <= 0) {
    std::cerr << "缺少 fake_netease 端口（FIXTURE_NETEASE_PORT 或 argv[1]）\n";
    return 2;
  }

  const std::string cookie = "MUSIC_U=fixture";
  api_enhanced::NeteaseTransportOptions transport_options;
  transport_options.api_base = "http://127.0.0.1:" + std::to_string(port);
  transport_options.cookie = cookie;
  transport_options.timeout_ms = 5000;
  transport_options.max_concurrency = 2;

  auto transport = api_enhanced::make_http_transport(transport_options);
  if (!transport) {
    std::cerr << "构造 NeteaseTransport 失败\n";
    return 2;
  }

  CallContext ctx;
  auto library = makeLibrary(transport, cookie);

  std::cout << "== PlaylistWriter 写链路 ==\n";

  auto created = library->create_playlist(
      "integration playlist", "integration description", ctx);
  check(created.ok(), "create_playlist 成功");
  if (!created.ok()) {
    std::cerr << "create_playlist: " << created.error().message << "\n";
    return 1;
  }
  const PlaylistRef playlist_ref = created.value().ref;
  check(playlist_ref.library_id == "netease-main",
        "创建结果 library_id=netease-main");
  check(playlist_ref.entity_type == EntityType::Playlist,
        "创建结果 entity_type=Playlist");
  check(playlist_ref.entity_id == "9000", "创建结果 id=9000");
  check(created.value().name == "integration playlist",
        "创建结果 name 正确");
  check(created.value().description == "integration description",
        "创建结果 description 正确");
  check(created.value().tracks.empty(), "新歌单曲目为空");

  auto added = library->add_tracks(
      playlist_ref, {trackRef(101), trackRef(102)}, std::nullopt, ctx);
  check(added.ok(), "add_tracks 追加成功");
  if (added.ok()) {
    check(added.value().tracks.size() == 2, "追加后曲目数为 2");
    check(added.value().tracks[0].ref.entity_id == "101" &&
              added.value().tracks[1].ref.entity_id == "102",
          "追加顺序为 101,102");
  }

  // position=0 也按既定决策忽略，仍追加到末尾。
  auto appended = library->add_tracks(
      playlist_ref, {trackRef(103)}, std::optional<std::size_t>{0}, ctx);
  check(appended.ok(), "add_tracks(position=0) 成功");
  if (appended.ok()) {
    check(appended.value().tracks.size() == 3, "忽略 position 后曲目数为 3");
    check(appended.value().tracks[2].ref.entity_id == "103",
          "position=0 仍追加到末尾");
  }

  auto removed = library->remove_tracks(playlist_ref, {1}, ctx);
  check(removed.ok(), "remove_tracks 成功");
  if (removed.ok()) {
    check(removed.value().tracks.size() == 2, "删除后曲目数为 2");
    check(removed.value().tracks[0].ref.entity_id == "101" &&
              removed.value().tracks[1].ref.entity_id == "103",
          "删除下标 1 后剩 101,103");
  }

  auto cleared = library->clear_playlist(playlist_ref, ctx);
  check(cleared.ok(), "clear_playlist 成功");
  if (cleared.ok()) {
    check(cleared.value().tracks.empty(), "清空后曲目为空");
  }

  auto renamed =
      library->rename_playlist(playlist_ref, "renamed playlist", ctx);
  check(renamed.ok(), "rename_playlist 成功");
  if (renamed.ok()) {
    check(renamed.value().name == "renamed playlist", "改名后 name 正确");
  }

  auto moved = library->move_track(playlist_ref, 0, 0, ctx);
  check(!moved.ok() && moved.error().code == ErrorCode::Unsupported,
        "move_track 返回 Unsupported");

  check(library->delete_playlist(playlist_ref, ctx).ok(),
        "delete_playlist 成功");

  const Json::Value before = stats(port);
  check(nestedInt(before, "writes", "without_cookie") == 0,
        "所有写请求都带 cookie");
  check(nestedInt(before, "writes", "with_cookie") >= 8,
        "写请求均被 fake_netease 记录");
  check(before["paths"]["/playlist/create"].asInt() == 1 &&
            before["paths"]["/playlist/delete"].asInt() == 1,
        "create/delete 端点各命中一次");

  std::cout << "== 无 cookie 快速失败 ==\n";
  auto no_cookie_library = makeLibrary(transport, "");
  auto denied = no_cookie_library->create_playlist("no cookie", "", ctx);
  check(!denied.ok() && denied.error().code == ErrorCode::AuthRequired,
        "无 cookie create 返回 AuthRequired");

  const Json::Value after = stats(port);
  check(nestedInt(after, "writes", "without_cookie") == 0,
        "无 cookie 没有写出请求");
  check(nestedInt(after, "writes", "with_cookie") ==
            nestedInt(before, "writes", "with_cookie"),
        "无 cookie 失败未增加写请求计数");
  check(after["paths"]["/playlist/create"].asInt() == 1,
        "无 cookie 失败未打到 create 端点");

  std::cout << "\nPASS=" << g_pass << " FAIL=" << g_fail << "\n";
  return g_fail == 0 ? 0 : 1;
}
