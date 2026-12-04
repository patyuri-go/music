#ifndef STREAM_HTTP_H
#define STREAM_HTTP_H

#include "http/server.h"

#include "core/error.h"
#include "io/byte_stream.h"
#include "media/domain.h"
#include "protocol/error.h"
#include "protocol/protocol.h"

#include <functional>
#include <memory>
#include <string>

// HTTP 侧的字节出口：把 ByteStream 按 Range 语义写成响应。
//
// 这是全进程唯一允许「把 locator 变成字节」的地方；locator 只经 MediaRouter
// （音频）或 ArtworkService（封面）流进来，不会出现在响应头或响应体里。
//
// 所有出字节的路由都走这里的 async 形态：由音频池/图片池的 worker 打开上游、
// 探总长、建响应，再用 Drogon 的异步流逐块推送。IO 线程只做参数解析与入队。
namespace stream_http {

using http_server::RequestPtr;
using http_server::ResponsePtr;
using protocol::Protocol;
using protocol::error_response;
using protocol::error_response_for;
using protocol::status_of;

// callback 可能在工作线程上被调用（Drogon 保证可从任意线程回调）。
using AsyncCallback = std::function<void(const ResponsePtr &)>;

// 运行时参数（来自 config 的 http_stream 段）。启动时注入一次。
//
// 上游水位不在这里：它属于字节层（`media_library::set_upstream_buffer_bytes`），
// HTTP 层只需要超时。
struct StreamHttpOptions {
  int send_timeout_ms = 30000;
  // 开流阶段预算；0 关闭。响应提交后即清除，不影响长音频。
  int setup_timeout_ms = 30000;
};
void configure(const StreamHttpOptions &options);

// 一步式无状态出流：MediaRouter::resolve_stream(OpenStream) -> prepare -> push。
// 给只认「一个 URL 出音频」的旧客户端（/api/v1/tracks/<ref>/stream、
// Jellyfin /Audio/...、Subsonic stream/download）用。
void serve_track_async(const RequestPtr &req,
                       const media_library::TrackRef &track, bool head_only,
                       Protocol protocol, AsyncCallback callback);

// 封面字节：ArtworkService::open -> prepare，附 ETag / Cache-Control，
// 命中 If-None-Match 时回 304。本地库与远端库同一入口。
void serve_artwork_async(const RequestPtr &req,
                         const media_library::ArtworkRef &artwork,
                         bool head_only, Protocol protocol,
                         AsyncCallback callback);

} // namespace stream_http

#endif // STREAM_HTTP_H
