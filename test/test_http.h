#ifndef MUSICD_TEST_HTTP_H
#define MUSICD_TEST_HTTP_H

// 测试用的最小 HTTP/1.1 客户端。
//
// 只依赖 POSIX socket，不引入额外库；支持：
//   - 自定义请求头（Range 等）
//   - 读取到 EOF（服务端一律 Connection: close）
//   - 解析响应头（键统一小写）
//   - chunked 响应体解码（musicd 的异步流用 Transfer-Encoding: chunked）
//   - 读到指定字节数就断开（模拟客户端中途放弃长流）
//   - recv 超时（避免服务端卡住时测试永久挂起）

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cctype>
#include <cstdlib>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace test_http {

struct Response {
  int status = 0;
  std::map<std::string, std::string> headers;
  std::string body;

  std::string header(const std::string &key) const {
    std::string lower = key;
    for (char &c : lower) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    const auto it = headers.find(lower);
    return it == headers.end() ? std::string() : it->second;
  }
};

inline std::string lower(std::string text) {
  for (char &c : text) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return text;
}

inline std::string trim(const std::string &text) {
  const std::size_t begin = text.find_first_not_of(" \t\r\n");
  if (begin == std::string::npos) {
    return {};
  }
  const std::size_t end = text.find_last_not_of(" \t\r\n");
  return text.substr(begin, end - begin + 1);
}

// 解码 chunked；遇到不完整数据时返回已解出的部分。
inline std::string decodeChunked(const std::string &raw) {
  std::string out;
  std::size_t pos = 0;
  while (pos < raw.size()) {
    const std::size_t line_end = raw.find("\r\n", pos);
    if (line_end == std::string::npos) {
      break;
    }
    const std::string size_text = raw.substr(pos, line_end - pos);
    char *end = nullptr;
    const unsigned long long size =
        std::strtoull(size_text.c_str(), &end, 16);
    if (end == size_text.c_str() || size == 0) {
      break;
    }
    const std::size_t data_begin = line_end + 2;
    if (data_begin + size > raw.size()) {
      out.append(raw, data_begin, raw.size() - data_begin);
      break;
    }
    out.append(raw, data_begin, static_cast<std::size_t>(size));
    pos = data_begin + static_cast<std::size_t>(size) + 2;
  }
  return out;
}

namespace detail {

// 连不上返回 -1。超时由 socket 选项控制，避免服务端卡住时测试永久挂起。
inline int connectTo(const std::string &host, int port, int recv_timeout_ms) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return -1;
  }
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<uint16_t>(port));
  if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
    ::close(fd);
    return -1;
  }
  if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) {
    ::close(fd);
    return -1;
  }
  if (recv_timeout_ms > 0) {
    timeval tv{};
    tv.tv_sec = recv_timeout_ms / 1000;
    tv.tv_usec = (recv_timeout_ms % 1000) * 1000;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  }
  return fd;
}

inline bool sendAll(int fd, const std::string &raw) {
  std::size_t sent = 0;
  while (sent < raw.size()) {
    const ssize_t n = ::send(fd, raw.data() + sent, raw.size() - sent, 0);
    if (n <= 0) {
      return false;
    }
    sent += static_cast<std::size_t>(n);
  }
  return true;
}

inline std::string buildRequest(const std::string &host, int port,
                                const std::string &method,
                                const std::string &path,
                                const std::string &body,
                                const std::vector<std::string> &extra_headers) {
  std::ostringstream req;
  req << method << " " << path << " HTTP/1.1\r\n";
  req << "Host: " << host << ":" << port << "\r\n";
  req << "Connection: close\r\n";
  for (const auto &header : extra_headers) {
    req << header << "\r\n";
  }
  if (!body.empty()) {
    req << "Content-Length: " << body.size() << "\r\n";
    req << "Content-Type: application/json\r\n";
  }
  req << "\r\n" << body;
  return req.str();
}

inline Response parseResponse(const std::string &raw) {
  Response resp;
  const std::size_t head_end = raw.find("\r\n\r\n");
  if (head_end == std::string::npos) {
    return resp;
  }
  const std::string head = raw.substr(0, head_end);
  const std::string body_raw = raw.substr(head_end + 4);

  std::istringstream lines(head);
  std::string line;
  bool first = true;
  while (std::getline(lines, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (first) {
      const std::size_t sp = line.find(' ');
      if (sp != std::string::npos) {
        resp.status = std::atoi(line.c_str() + sp + 1);
      }
      first = false;
      continue;
    }
    const std::size_t colon = line.find(':');
    if (colon != std::string::npos) {
      resp.headers[lower(trim(line.substr(0, colon)))] =
          trim(line.substr(colon + 1));
    }
  }

  if (lower(resp.headers["transfer-encoding"]).find("chunked") !=
      std::string::npos) {
    resp.body = decodeChunked(body_raw);
  } else {
    resp.body = body_raw;
  }
  return resp;
}

} // namespace detail

// 正常请求：读到 EOF。recv_timeout_ms<=0 表示不设超时。
inline Response httpRequest(
    const std::string &host, int port, const std::string &method,
    const std::string &path, const std::string &body = std::string(),
    const std::vector<std::string> &extra_headers = {},
    int recv_timeout_ms = 0) {
  const int fd = detail::connectTo(host, port, recv_timeout_ms);
  if (fd < 0) {
    return {};
  }
  if (!detail::sendAll(fd, detail::buildRequest(host, port, method, path, body,
                                                extra_headers))) {
    ::close(fd);
    return {};
  }

  std::string raw;
  char buf[16384];
  ssize_t n = 0;
  while ((n = ::recv(fd, buf, sizeof(buf), 0)) > 0) {
    raw.append(buf, static_cast<std::size_t>(n));
  }
  ::close(fd);
  return detail::parseResponse(raw);
}

// 半开请求：读到响应体至少 byte_limit 字节就主动断开，模拟客户端中途
// 放弃长流（播放器拖动/关闭）。返回已读到的部分，body 可能被截断。
//
// 断连用 shutdown(SHUT_RDWR) + close：让服务端立刻看到 FIN，而不是等
// 内核缓冲里的数据被读完。
inline Response httpRequestPartial(
    const std::string &host, int port, const std::string &method,
    const std::string &path, std::size_t byte_limit,
    const std::string &body = std::string(),
    const std::vector<std::string> &extra_headers = {},
    int recv_timeout_ms = 10000) {
  const int fd = detail::connectTo(host, port, recv_timeout_ms);
  if (fd < 0) {
    return {};
  }
  if (!detail::sendAll(fd, detail::buildRequest(host, port, method, path, body,
                                                extra_headers))) {
    ::close(fd);
    return {};
  }

  std::string raw;
  char buf[16384];
  for (;;) {
    const std::size_t head_end = raw.find("\r\n\r\n");
    if (head_end != std::string::npos &&
        raw.size() - (head_end + 4) >= byte_limit) {
      break;
    }
    const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
    if (n <= 0) {
      break;
    }
    raw.append(buf, static_cast<std::size_t>(n));
  }
  ::shutdown(fd, SHUT_RDWR);
  ::close(fd);
  return detail::parseResponse(raw);
}

} // namespace test_http

#endif // MUSICD_TEST_HTTP_H