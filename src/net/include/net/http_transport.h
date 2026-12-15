#ifndef HTTP_TRANSPORT_H
#define HTTP_TRANSPORT_H

#include "core/request_cancel.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace http_client {

enum class TransportError {
  None = 0,
  Timeout,
  Cancelled,
  Dns,
  Connect,
  Tls,
  Other,
};

struct Response {
  long status = 0;
  std::string body;
  std::map<std::string, std::string> headers;
  // 多条 Set-Cookie 不能进 map：同名 key 会互相覆盖。按服务端顺序保留原文。
  std::vector<std::string> set_cookie;
  // 传输失败时 status 为 0，这里区分超时、取消与网络错误。
  TransportError transport_error = TransportError::None;
  std::string header(const std::string &key) const;
};

// 返回 true 表示调用方已放弃（断连或请求预算耗尽），传输应立即中止。
using CancelHook = musicd::CancelHook;

// 一次性请求的 seam：只抽象 request，不抽象流式 GET。
//
// 存在的理由是可替换、需要 fake：网易云客户端测试可以注入一个返回固定
// 响应的实现，而不必起本地 HTTP 服务。`openStream` 是具体传输实现，
// 没有 fake 需求，因此不虚拟化。
class HttpTransport {
public:
  virtual ~HttpTransport() = default;

  // `timeout_ms > 0` 限制整个请求（连接 + 传输）的时长；0 用默认值。
  // `cancelled` 在传输期间被周期性调用，返回 true 即中止。
  virtual Response request(const std::string &method, const std::string &path,
                           const std::vector<std::string> &extra_headers,
                           const std::string &body,
                           const CancelHook &cancelled = {},
                           std::int64_t timeout_ms = 0) = 0;
};

} // namespace http_client

#endif // HTTP_TRANSPORT_H
