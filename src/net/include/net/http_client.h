#ifndef HTTP_CLIENT_H
#define HTTP_CLIENT_H

#include "core/request_cancel.h"

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

// 轻量同步 HTTP 客户端（libcurl）。
//
// 只覆盖本进程真实用到的两件事：
//   1. 一次性请求（api-enhanced 的 JSON 接口）；
//   2. 顺序流式 GET（远端音频流）。
// WebDAV 专用能力（PROPFIND/MOVE 等）已删除；这里不依赖 asio/OpenSSL。
namespace http_client {

struct Url {
  bool https = false;
  std::string host;
  std::string port;
  std::string user;
  std::string pass;
  std::string path; // 已百分号编码的绝对路径，以 '/' 开头
};

// `http(s)://[user:pass@]host[:port][/path]`
bool parseUrl(const std::string &url, Url &out);

// 判断字符串是否为 http/https URL。
bool isHttpUrl(const std::string &url);

// 对单个路径片段做百分号编码（保留 unreserved 字符）。
std::string encodePathSegment(const std::string &segment);

// 由 base 的 scheme/host/port 与已编码路径拼出完整 URL。
std::string buildUrl(const Url &base, const std::string &encoded_path);

struct Response {
  long status = 0;
  std::string body;
  std::map<std::string, std::string> headers;
  std::string header(const std::string &key) const;
};

// 返回 true 表示调用方已放弃（断连或请求预算耗尽），传输应立即中止。
using CancelHook = musicd::CancelHook;

// 同步 HTTP/1.1 客户端。
class Client {
public:
  explicit Client(Url base) : base_(std::move(base)) {}

  const Url &base() const { return base_; }

  // `timeout_ms > 0` 限制整个请求（连接 + 传输）的时长；0 用默认值。
  // `cancelled` 在传输期间被 libcurl 周期性调用，返回 true 即中止。
  Response request(const std::string &method, const std::string &path,
                   const std::vector<std::string> &extra_headers,
                   const std::string &body,
                   const CancelHook &cancelled = {},
                   std::int64_t timeout_ms = 0);

private:
  Url base_;
};

// 流式读取句柄：保持连接，逐块读取响应体（不整块进内存）。
struct Stream {
  std::function<long long(char *buf, std::size_t n)> read;
  std::function<void()> close;
  int status = 0;
  long long length = -1;
  std::map<std::string, std::string> headers;
  // libcurl 的 CURLcode；0 表示没有传输错误。
  int error = 0;
  // 等待响应头是否超时。与正文耗时无关。
  bool timed_out = false;
};

// 打开一个 GET 流（支持 Range 透传）。返回时响应头已就绪；失败时 status 为 0。
//
// `header_timeout_ms` 只限制「响应头就绪」的等待：上游连上了却不回包时，
// 不能让调用方无限挂着。正文不设总时长上限，否则长音频会被截断。
//
// `max_redirects > 0` 时跟随 3xx（只允许 http/https）。中间跳转的响应头
// 不算「就绪」，返回的 status / headers 是最终一跳的。默认 0 = 不跟随，
// 与旧的直连语义一致。
//
// `buffer_bytes` 是生产者与消费者之间的字节水位：curl 写回调攒到这个量就
// 阻塞，直到读侧消费。没有它，慢消费者会让整个远端文件堆进内存。
// 传 0 使用默认值（1 MiB）。
//
// `abandon` 是调用方的放弃判据（客户端断开 / 请求预算耗尽）。它在等待
// 响应头期间被轮询，也会在 curl 的 progress 回调里被调用；返回 true 时
// 立即中止上游，`timed_out` 保持 false（这不是超时）。
Stream openStream(const Url &base, const std::string &path,
                  const std::vector<std::string> &extra_headers,
                  std::int64_t header_timeout_ms = 0,
                  int max_redirects = 0,
                  std::size_t buffer_bytes = 0,
                  CancelHook abandon = {});

} // namespace http_client

#endif // HTTP_CLIENT_H