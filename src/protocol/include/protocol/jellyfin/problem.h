#ifndef PROTOCOL_JELLYFIN_PROBLEM_H
#define PROTOCOL_JELLYFIN_PROBLEM_H

#include "http/server.h"

#include <string>

namespace jellyfin {

// 门面错误体：Jellyfin 用 ProblemDetails（不引第三方，按 OpenAPI 的
// components.schemas.ProblemDetails 手拼）。状态码仍是真实 HTTP 状态。
//
// `detail` 为空时省略该字段，与既有 API 响应保持一致。
http_server::ResponsePtr problem_response(
    int status, const std::string &title, const std::string &detail = {});

// 流式出口用：`detail` 总是输出（即使为空），`instance` 非空时附上
// `instance: "library://<id>"`。保持与重构前 stream_http 的字节一致。
http_server::ResponsePtr problem_response_with_instance(
    int status, const std::string &title, const std::string &detail,
    const std::string &instance);

} // namespace jellyfin

#endif // PROTOCOL_JELLYFIN_PROBLEM_H
