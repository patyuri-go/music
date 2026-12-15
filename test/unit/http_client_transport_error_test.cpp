// 真实 HTTP 客户端的传输错误分类测试。
//
// 只用 127.0.0.1 上的临时监听套接字模拟挂起/拒绝连接，不访问外部网络。

#include "net/http_client.h"

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>

namespace {

class HangingServer {
public:
  HangingServer() {
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) {
      return;
    }
    int reuse = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (::bind(listen_fd_, reinterpret_cast<sockaddr *>(&address),
               sizeof(address)) != 0) {
      return;
    }
    socklen_t length = sizeof(address);
    if (::getsockname(listen_fd_, reinterpret_cast<sockaddr *>(&address),
                      &length) != 0) {
      return;
    }
    port_ = ntohs(address.sin_port);
    if (::listen(listen_fd_, 4) != 0) {
      return;
    }
    thread_ = std::thread([this] { run(); });
  }

  ~HangingServer() {
    stop_.store(true);
    if (thread_.joinable()) {
      thread_.join();
    }
    if (listen_fd_ >= 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
    }
  }

  HangingServer(const HangingServer &) = delete;
  HangingServer &operator=(const HangingServer &) = delete;

  bool ok() const { return listen_fd_ >= 0 && port_ > 0; }
  std::string base_url() const {
    return "http://127.0.0.1:" + std::to_string(port_);
  }

private:
  void run() {
    while (!stop_.load()) {
      pollfd listening{listen_fd_, POLLIN, 0};
      const int ready = ::poll(&listening, 1, 50);
      if (ready <= 0) {
        continue;
      }
      const int client = ::accept(listen_fd_, nullptr, nullptr);
      if (client < 0) {
        continue;
      }
      std::string request;
      while (!stop_.load() && request.find("\r\n\r\n") == std::string::npos) {
        pollfd readable{client, POLLIN, 0};
        const int got = ::poll(&readable, 1, 50);
        if (got <= 0) {
          continue;
        }
        char buffer[4096];
        const ssize_t count = ::recv(client, buffer, sizeof(buffer), 0);
        if (count <= 0) {
          break;
        }
        request.append(buffer, static_cast<std::size_t>(count));
      }
      while (!stop_.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
      ::close(client);
    }
  }

  int listen_fd_ = -1;
  int port_ = 0;
  std::atomic<bool> stop_{false};
  std::thread thread_;
};

bool parse_base(const HangingServer &server, http_client::Url &out) {
  return server.ok() && http_client::parseUrl(server.base_url(), out);
}

TEST(HttpClientTransportErrorTest, ReportsTimeoutOnHangingServer) {
  HangingServer server;
  ASSERT_TRUE(server.ok());
  http_client::Url base;
  ASSERT_TRUE(parse_base(server, base));
  http_client::Client client(base);

  const auto response =
      client.request("GET", "/hang", {}, {}, {}, 80);

  EXPECT_EQ(response.status, 0L);
  EXPECT_EQ(response.transport_error,
            http_client::TransportError::Timeout);
}

TEST(HttpClientTransportErrorTest, ReportsCancellationFromCancelHook) {
  HangingServer server;
  ASSERT_TRUE(server.ok());
  http_client::Url base;
  ASSERT_TRUE(parse_base(server, base));
  http_client::Client client(base);

  const auto start = std::chrono::steady_clock::now();
  const auto response = client.request(
      "GET", "/hang", {}, {},
      [start] {
        return std::chrono::steady_clock::now() - start >=
               std::chrono::milliseconds(50);
      },
      5000);

  EXPECT_EQ(response.status, 0L);
  EXPECT_EQ(response.transport_error,
            http_client::TransportError::Cancelled);
}

TEST(HttpClientTransportErrorTest, ReportsConnectFailureForClosedPort) {
  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(fd, 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;
  ASSERT_EQ(::bind(fd, reinterpret_cast<sockaddr *>(&address),
                   sizeof(address)),
            0);
  socklen_t length = sizeof(address);
  ASSERT_EQ(::getsockname(fd, reinterpret_cast<sockaddr *>(&address), &length),
            0);
  const int port = ntohs(address.sin_port);
  ::close(fd);

  http_client::Url base;
  ASSERT_TRUE(http_client::parseUrl(
      "http://127.0.0.1:" + std::to_string(port), base));
  http_client::Client client(base);

  const auto response = client.request("GET", "/", {}, {}, {}, 1000);

  EXPECT_EQ(response.status, 0L);
  EXPECT_EQ(response.transport_error,
            http_client::TransportError::Connect);
}

} // namespace
