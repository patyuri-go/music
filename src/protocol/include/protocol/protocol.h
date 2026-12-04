#ifndef PROTOCOL_PROTOCOL_H
#define PROTOCOL_PROTOCOL_H

namespace protocol {

// 门面协议：只决定错误响应体的形态，字节出口与响应头完全一致。
//
// - `Native`：`/api/` 的统一 JSON（`{"error":{...}}`）。
// - `Subsonic`：`{"subsonic-response":{status:"failed",...}}`，且按规范用
//   HTTP 200 返回（错误只体现在信封里）。
// - `Jellyfin`：`ProblemDetails` JSON（`{type,title,status,detail}`）+ 真实
//   状态码。
enum class Protocol { Native, Subsonic, Jellyfin };

} // namespace protocol

#endif // PROTOCOL_PROTOCOL_H
