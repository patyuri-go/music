#ifndef PROTOCOL_ERROR_H
#define PROTOCOL_ERROR_H

#include "core/error.h"
#include "http/server.h"
#include "protocol/protocol.h"

namespace protocol {

// ErrorCode -> HTTP 状态码。全进程只此一份。
int status_of(media_library::ErrorCode code) noexcept;

// 失败的原生响应体：{"error":{code,message,library_id,capability,restriction,
// retryable,retry_after}}；details / internal_cause 永不输出。
http_server::ResponsePtr error_response(const media_library::Error &error);

// 按门面协议渲染错误体（状态码见 protocol.h 的 Protocol 注释）。
// `content-length` 等响应头不分协议；`Retry-After` 在三种协议下都照发。
http_server::ResponsePtr error_response_for(protocol::Protocol protocol,
                                            const media_library::Error &error);

} // namespace protocol

#endif // PROTOCOL_ERROR_H
