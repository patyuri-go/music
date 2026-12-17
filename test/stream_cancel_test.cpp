// 流式取消验收测试：客户端读到一半就断开时，服务端要及时释放 worker 与
// 上游连接，且后续请求仍能拿到完整字节。
//
// 用法：build/bin/test/stream_cancel_test [host] [port] [storage_port]
// 依赖 run_integration.sh 导出的夹具环境变量、假 PostgreSQL、假存储与假网易云。
// 退出码 0 表示全部通过。

#include "fixture_ids.h"
#include "test_http.h"

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

using test_http::Response;

std::string env(const char *key, const std::string &fallback = {}) {
  const char *value = std::getenv(key);
  return value == nullptr ? fallback : std::string{value};
}

std::string requireEnv(const char *key) {
  const std::string value = env(key);
  if (value.empty()) {
    std::cerr << "缺少环境变量 " << key << "（先运行 test_fixture seed）\n";
    std::exit(2);
  }
  return value;
}

int g_pass = 0;
int g_fail = 0;

void check(bool ok, const std::string &msg) {
  if (ok) {
    ++g_pass;
    std::cout << "  PASS  " << msg << "\n";
  } else {
    ++g_fail;
    std::cout << "  FAIL  " << msg << "\n";
  }
}

struct Config {
  std::string host{"127.0.0.1"};
  int port{5667};
  int storage_port{15666};
};

Response get(const Config &cfg, const std::string &path,
             int recv_timeout_ms = 10000) {
  return test_http::httpRequest(cfg.host, cfg.port, "GET", path,
                                std::string(), {}, recv_timeout_ms);
}

// 读到 byte_limit 字节就断开，模拟播放器中途停止。
Response getPartial(const Config &cfg, const std::string &path,
                    std::size_t byte_limit, int recv_timeout_ms = 10000) {
  return test_http::httpRequestPartial(cfg.host, cfg.port, "GET", path,
                                       byte_limit, std::string(), {},
                                       recv_timeout_ms);
}

// 与 fake_storage 的 patternBytes/wavBytes 保持一致。
std::string localWavBytes(std::size_t size, unsigned seed) {
  std::string out(size, '\0');
  for (std::size_t i = 0; i < size; ++i) {
    out[i] = static_cast<char>((i * 31 + seed * 17 + 7) % 251);
  }
  if (out.size() >= 12) {
    const char riff[] = {'R', 'I', 'F', 'F'};
    const char wave[] = {'W', 'A', 'V', 'E'};
    for (int i = 0; i < 4; ++i) {
      out[static_cast<std::size_t>(i)] = riff[i];
      out[static_cast<std::size_t>(8 + i)] = wave[i];
    }
  }
  return out;
}

// 与 fake_storage 的 jpegBytes(65536, 3) 保持一致。
std::string albumJpegBytes() {
  std::string out(65536, '\0');
  for (std::size_t i = 0; i < out.size(); ++i) {
    out[i] = static_cast<char>((i * 31 + 3 * 17 + 7) % 251);
  }
  const unsigned char magic[] = {0xFF, 0xD8, 0xFF, 0xE0};
  for (std::size_t i = 0; i < sizeof(magic); ++i) {
    out[i] = static_cast<char>(magic[i]);
  }
  return out;
}

bool starts_with(const std::string &value, const std::string &prefix) {
  return value.size() >= prefix.size() &&
         value.compare(0, prefix.size(), prefix) == 0;
}

} // namespace

int main(int argc, char **argv) {
  Config cfg;
  if (argc > 1) {
    cfg.host = argv[1];
  }
  if (argc > 2) {
    cfg.port = std::atoi(argv[2]);
  }
  if (argc > 3) {
    cfg.storage_port = std::atoi(argv[3]);
  }

  // 12 号曲目：本地无实体，取流会走到网易云（chunked、无 Content-Length）。
  const std::string remote_stream_ref = requireEnv("FIXTURE_TRACK_NULL_REF");
  // 10 号曲目：本地有实体，取流直接读假存储（有 Content-Length）。
  const std::string local_stream_ref = requireEnv("FIXTURE_TRACK_ROLE_REF");

  // 默认音频池 4 个 worker；多断几条，若 worker 泄漏，后续完整请求会卡住
  // 直到 recv 超时，而不是正常返回。
  constexpr int kAbandonRounds = 6;

  std::cout << "== 远端流提前断开 ==\n";
  for (int i = 0; i < kAbandonRounds; ++i) {
    const Response partial =
        getPartial(cfg, "/api/v1/tracks/" + remote_stream_ref + "/stream",
                   4096);
    check(partial.status == 200,
          "第 " + std::to_string(i + 1) + " 次读到一半断开 -> 200（实际 " +
              std::to_string(partial.status) + "）");
  }
  // 断连后立刻再取一次完整流：worker 若没释放，这里会排在池里直到超时。
  const Response remote_full =
      get(cfg, "/api/v1/tracks/" + remote_stream_ref + "/stream");
  check(remote_full.status == 200,
        "断连后完整取流 -> 200（实际 " + std::to_string(remote_full.status) +
            "）");
  check(remote_full.body == fixture::kNeteaseAudioBytes(),
        "断连后完整取流字节正确（" + std::to_string(remote_full.body.size()) +
            " 字节）");

  std::cout << "\n== 本地流提前断开 ==\n";
  for (int i = 0; i < kAbandonRounds; ++i) {
    const Response partial =
        getPartial(cfg, "/api/v1/tracks/" + local_stream_ref + "/stream", 4096);
    check(partial.status == 200,
          "第 " + std::to_string(i + 1) + " 次读到一半断开 -> 200（实际 " +
              std::to_string(partial.status) + "）");
  }
  const Response local_full =
      get(cfg, "/api/v1/tracks/" + local_stream_ref + "/stream");
  check(local_full.status == 200,
        "断连后完整取流 -> 200（实际 " + std::to_string(local_full.status) +
            "）");
  check(local_full.body.size() ==
            static_cast<std::size_t>(fixture::kSizeBytes),
        "断连后完整取流长度正确（" +
            std::to_string(local_full.body.size()) + " 字节）");
  check(local_full.body == localWavBytes(fixture::kSizeBytes, 1),
        "断连后完整取流字节正确");
  check(starts_with(local_full.body, "RIFF"),
        "本地流以 RIFF 开头");

  std::cout << "\n== 封面提前断开 ==\n";
  // 本地曲目解析到专辑封面实体（假存储的 64KiB JPEG）。
  for (int i = 0; i < kAbandonRounds; ++i) {
    const Response partial =
        getPartial(cfg, "/api/v1/tracks/" + local_stream_ref + "/artwork", 2048);
    check(partial.status == 200,
          "第 " + std::to_string(i + 1) + " 次封面读到一半断开 -> 200（实际 " +
              std::to_string(partial.status) + "）");
  }
  const Response artwork_full =
      get(cfg, "/api/v1/tracks/" + local_stream_ref + "/artwork");
  check(artwork_full.status == 200,
        "断连后完整取封面 -> 200（实际 " +
            std::to_string(artwork_full.status) + "）");
  check(artwork_full.body == albumJpegBytes(), "断连后封面字节正确");

  std::cout << "\n== 断开后服务仍健康 ==\n";
  const Response health = get(cfg, "/api/v1/libraries");
  check(health.status == 200,
        "GET /api/v1/libraries -> 200（实际 " +
            std::to_string(health.status) + "）");
  check(health.body.find("\"priority\"") == std::string::npos,
        "/api/v1/libraries 不再输出 priority 字段");

  std::cout << "\n结果: PASS=" << g_pass << " FAIL=" << g_fail << "\n";
  return g_fail == 0 ? 0 : 1;
}
