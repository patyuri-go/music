#include "protocol/error.h"

#include "core/json_util.h"
#include "http/util.h"
#include "protocol/jellyfin/problem.h"
#include "protocol/subsonic/envelope.h"

#include <json/json.h>

#include <string>

namespace protocol {
namespace {

using media_library::Error;
using media_library::ErrorCode;

// 唯一一份 ErrorCode -> HTTP 状态码映射；门面不要再各自抄一遍。
int status_for(ErrorCode code) noexcept {
  switch (code) {
  case ErrorCode::InvalidRequest:
    return 400;
  case ErrorCode::AuthRequired:
    return 401;
  case ErrorCode::PermissionDenied:
    return 403;
  case ErrorCode::NotFound:
    return 404;
  case ErrorCode::Conflict:
    return 409;
  case ErrorCode::PlaybackExpired:
    return 410;
  case ErrorCode::RateLimited:
    return 429;
  case ErrorCode::Unsupported:
    return 501;
  case ErrorCode::ProviderUnavailable:
    return 503;
  case ErrorCode::Timeout:
    return 504;
  case ErrorCode::Cancelled:
    return 499;
  case ErrorCode::Internal:
    return 500;
  }
  return 500;
}

Json::Value error_json(const Error &error) {
  Json::Value detail;
  detail["code"] = std::string(media_library::error_code_name(error.code));
  detail["message"] = error.message;
  if (!error.library_id.empty()) {
    detail["library_id"] = error.library_id;
  }
  if (!error.capability.empty()) {
    detail["capability"] = error.capability;
  }
  if (error.restriction.has_value()) {
    detail["restriction"] =
        std::string(media_library::restriction_code_name(*error.restriction));
  }
  detail["retryable"] = error.retryable;
  if (error.retry_after.has_value()) {
    detail["retry_after"] = static_cast<Json::Int64>(*error.retry_after);
  }
  // details 与 internal_cause 是诊断字段，绝不出现在响应里。
  Json::Value body;
  body["error"] = std::move(detail);
  return body;
}

// Subsonic：错误一律 HTTP 200（规范如此），错误只在信封里。
http_server::ResponsePtr subsonic_error(const Error &error) {
  const subsonic::Code code = subsonic::code_of(error.code);
  std::string message = error.message;
  if (code == subsonic::Code::Ok) {
    // 没有对应码（超时/上游不可用/内部错误）：把内部错误名写进 message，
    // 否则客户端只能看到一个 code=0 的哑巴错误。
    const std::string name = subsonic::error_name(error.code);
    message = message.empty() ? name : message + " (" + name + ")";
  }
  return subsonic::failure_response(code, message);
}

// Jellyfin：ProblemDetails，状态码用真实 HTTP 状态。
http_server::ResponsePtr jellyfin_error(const Error &error) {
  const int status = status_for(error.code);
  return jellyfin::problem_response_with_instance(
      status, std::string(media_library::error_code_name(error.code)),
      error.message, error.library_id);
}

} // namespace

int status_of(ErrorCode code) noexcept { return status_for(code); }

http_server::ResponsePtr error_response(const Error &error) {
  http_server::ResponsePtr res =
      http_util::jsonResponse(status_for(error.code),
                              json_util::dump(error_json(error)));
  if (error.retry_after.has_value()) {
    res->addHeader("Retry-After", std::to_string(*error.retry_after));
  }
  return res;
}

http_server::ResponsePtr error_response_for(Protocol protocol,
                                            const Error &error) {
  http_server::ResponsePtr res;
  switch (protocol) {
  case Protocol::Subsonic:
    // Subsonic 规范里错误也用 HTTP 200，错误只在信封里。
    res = subsonic_error(error);
    break;
  case Protocol::Jellyfin:
    res = jellyfin_error(error);
    break;
  case Protocol::Native:
  default:
    res = error_response(error);
    break;
  }
  // 响应头不分协议：Retry-After 三种门面都照发（Subsonic 客户端也认这个头）。
  if (res != nullptr && error.retry_after.has_value() &&
      res->getHeader("retry-after").empty()) {
    res->addHeader("Retry-After", std::to_string(*error.retry_after));
  }
  return res;
}

} // namespace protocol
