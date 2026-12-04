#ifndef NET_HTTP_STREAM_H
#define NET_HTTP_STREAM_H

#include "io/byte_stream.h"
#include "net/http_client.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace media_library {

// 远端（http/https/WebDAV）流。连接惰性建立；seek 靠带 Range 重开连接。
// `size` 未知时传 nullopt 或 -1，运行时从响应头补齐。
// `seekable=false` 表示源明确不支持 Range（此时拒绝非零 seek）。
// `open_timeout_ms > 0` 时限制等待响应头的时间；超时按 ErrorCode::Timeout 上报。
// `max_redirects > 0` 时跟随 3xx（只允许 http/https）：存储节点可以把
// 上游直链以 302 交出来，由本进程跟随后再读字节。
//
// prepare() 是「探针」：它只验证定位器本身可用，遇到 3xx 就只记下 Location
// （绝对 http/https 地址），不跟过去。真正读取时直连该地址并按需再跟随
// `max_redirects`。这样一次 seek 只付一次存储节点的成本，而不是「探针连
// 一次 + Range 重连一次」两份；代价是云侧的 4xx/5xx 会推迟到首块读取才
// 暴露（此时响应头已发出）。
// `buffer_bytes` 是生产端（libcurl 写回调）与消费端之间的字节水位，决定
// 「最多能提前下载多少」；0 表示用 defaults 里配置的水位。
//
// `abandon` 是调用方的放弃判据（客户端断开 / 请求预算耗尽）：等待响应头
// 期间被轮询，curl progress 回调也会调用它，命中后立即中止上游。
Result<std::unique_ptr<ByteStream>> make_http_stream(
    std::string locator, std::string mime_type,
    std::optional<std::int64_t> size = std::nullopt, bool seekable = true,
    std::int64_t open_timeout_ms = 0, int max_redirects = 0,
    std::size_t buffer_bytes = 0, http_client::CancelHook abandon = {});

// 由启动代码注入（来自 config 的 http_stream.upstream_buffer_bytes）。
// 单独放在这里而不是让 media_library 反向依赖 stream_http：字节层只需要
// 一个数字，不需要知道 HTTP 层的存在。未注入时沿用 http_client 的默认值。
void set_upstream_buffer_bytes(std::size_t bytes);

} // namespace media_library

#endif // NET_HTTP_STREAM_H
