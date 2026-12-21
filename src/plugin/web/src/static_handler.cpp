#include "static_handler.h"

#include "core/mime.h"
#include "web_internal.h"

#include <cstdint>
#include <fstream>
#include <iterator>
#include <system_error>
#include <vector>

namespace fs = std::filesystem;

namespace musicd::plugin::detail {
namespace {

constexpr std::size_t kMaxStaticPathBytes = 4096;

bool is_control(unsigned char c) { return c < 0x20 || c == 0x7f; }

int hex_value(char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  return -1;
}

// 严格百分号解码：只接受 %XX；解码后出现 NUL/控制字符、'/'、'\'、'?'、'#'
// 一律视为非法（编码穿越的统一拒绝点）。
bool decode_tail(const std::string &raw, std::string &out) {
  out.clear();
  out.reserve(raw.size());
  for (std::size_t i = 0; i < raw.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(raw[i]);
    if (c == '%') {
      if (i + 2 >= raw.size()) {
        return false;
      }
      const int hi = hex_value(raw[i + 1]);
      const int lo = hex_value(raw[i + 2]);
      if (hi < 0 || lo < 0) {
        return false;
      }
      const unsigned char decoded = static_cast<unsigned char>(hi * 16 + lo);
      if (decoded == 0 || is_control(decoded) || decoded == '/' ||
          decoded == '\\' || decoded == '?' || decoded == '#') {
        return false;
      }
      out.push_back(static_cast<char>(decoded));
      i += 2;
      continue;
    }
    if (c == 0 || is_control(c) || c == '\\' || c == '?' || c == '#') {
      return false;
    }
    out.push_back(static_cast<char>(c));
  }
  return true;
}

bool split_static_segments(const std::string &decoded,
                           std::vector<std::string> &segments) {
  segments.clear();
  if (decoded.empty()) {
    return true;
  }
  std::size_t start = 0;
  while (true) {
    const std::size_t slash = decoded.find('/', start);
    const std::size_t end = slash == std::string::npos ? decoded.size() : slash;
    const std::string segment = decoded.substr(start, end - start);
    // 空段（首尾或连续斜杠）、"."/".."、点文件/隐藏段全部拒绝。
    if (segment.empty() || segment[0] == '.') {
      return false;
    }
    segments.push_back(segment);
    if (slash == std::string::npos) {
      break;
    }
    start = slash + 1;
  }
  return true;
}

// 目标必须严格位于根目录之内（根本身不算）。
bool is_within_root(const fs::path &root, const fs::path &candidate) {
  auto root_it = root.begin();
  auto candidate_it = candidate.begin();
  for (; root_it != root.end(); ++root_it, ++candidate_it) {
    if (candidate_it == candidate.end() || *root_it != *candidate_it) {
      return false;
    }
  }
  return candidate_it != candidate.end();
}

WebModule::HttpResponse not_found() {
  return make_error_response(ErrorCode::NotFound, "静态文件不存在");
}

WebModule::HttpResponse io_failure() {
  return make_error_response(ErrorCode::Internal, "静态文件读取失败");
}

} // namespace

bool validate_static_directory(const fs::path &plugin_root,
                               const std::string &dir, fs::path &canonical_root,
                               std::string &error) {
  error.clear();
  if (dir.empty()) {
    error = "dir 不能为空";
    return false;
  }
  if (dir.size() > kMaxStaticPathBytes) {
    error = "dir 过长";
    return false;
  }
  for (char raw : dir) {
    const unsigned char c = static_cast<unsigned char>(raw);
    if (c == 0 || is_control(c) || c == '\\') {
      error = "dir 包含非法字符";
      return false;
    }
  }
  const fs::path relative(dir);
  if (relative.is_absolute()) {
    error = "dir 必须是相对路径";
    return false;
  }
  for (const auto &part : relative) {
    const std::string segment = part.string();
    if (segment.empty() || segment == "." || segment == "..") {
      error = "dir 不能包含空段、. 或 ..";
      return false;
    }
  }

  std::error_code ec;
  const fs::path root = fs::weakly_canonical(plugin_root, ec);
  if (ec || !fs::is_directory(root, ec)) {
    error = "插件根目录不可用";
    return false;
  }
  const fs::path candidate = fs::weakly_canonical(root / relative, ec);
  if (ec || !fs::is_directory(candidate, ec)) {
    error = "静态目录不存在或不是目录";
    return false;
  }
  if (!is_within_root(root, candidate)) {
    error = "静态目录超出插件根目录";
    return false;
  }
  canonical_root = candidate;
  return true;
}

WebModule::HttpResponse serve_static(const fs::path &root,
                                     const std::string &tail, bool head) {
  std::string decoded;
  if (!decode_tail(tail, decoded)) {
    return not_found();
  }
  if (decoded.size() > kMaxStaticPathBytes) {
    return not_found();
  }

  std::vector<std::string> segments;
  if (!split_static_segments(decoded, segments)) {
    return not_found();
  }

  fs::path relative;
  if (segments.empty()) {
    relative = "index.html";
  } else {
    for (const auto &segment : segments) {
      relative /= segment;
    }
  }

  std::error_code ec;
  const fs::path candidate = fs::weakly_canonical(root / relative, ec);
  if (ec || !is_within_root(root, candidate)) {
    return not_found();
  }
  if (!fs::is_regular_file(candidate, ec)) {
    return not_found();
  }

  std::ifstream input(candidate, std::ios::binary);
  if (!input) {
    return io_failure();
  }
  std::string body((std::istreambuf_iterator<char>(input)),
                   std::istreambuf_iterator<char>());
  if (input.bad()) {
    return io_failure();
  }

  WebModule::HttpResponse response;
  response.status = 200;
  response.content_type = mimeType(candidate);
  response.headers["Content-Length"] = std::to_string(body.size());
  if (!head) {
    response.body = std::move(body);
  }
  return response;
}

} // namespace musicd::plugin::detail
