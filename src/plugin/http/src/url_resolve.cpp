#include "url_resolve.h"

#include <cctype>
#include <string>
#include <utility>
#include <vector>

namespace musicd::plugin::detail {
namespace {

std::string trim(const std::string &text) {
  std::size_t begin = 0;
  while (begin < text.size() &&
         std::isspace(static_cast<unsigned char>(text[begin])) != 0) {
    ++begin;
  }
  std::size_t end = text.size();
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) {
    --end;
  }
  return text.substr(begin, end - begin);
}

bool has_control(const std::string &text) {
  for (const unsigned char c : text) {
    if (c < 0x20 || c == 0x7F) {
      return true;
    }
  }
  return false;
}

bool has_scheme(const std::string &text) {
  if (text.empty() ||
      std::isalpha(static_cast<unsigned char>(text.front())) == 0) {
    return false;
  }
  for (std::size_t i = 1; i < text.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    if (c == ':') {
      return true;
    }
    if (std::isalnum(c) == 0 && c != '+' && c != '-' && c != '.') {
      return false;
    }
  }
  return false;
}

std::string origin_of(const http_client::Url &url) {
  std::string out = url.https ? "https://" : "http://";
  out += url.host;
  if (!url.port.empty()) {
    out.push_back(':');
    out += url.port;
  }
  return out;
}

std::string normalize_path(const std::string &path) {
  std::string rest = path;
  const std::size_t fragment = rest.find('#');
  if (fragment != std::string::npos) {
    rest.erase(fragment);
  }
  std::string query;
  const std::size_t question = rest.find('?');
  if (question != std::string::npos) {
    query = rest.substr(question);
    rest.erase(question);
  }
  if (rest.empty() || rest.front() != '/') {
    rest.insert(rest.begin(), '/');
  }
  const bool trailing_slash = rest.size() > 1 && rest.back() == '/';

  std::vector<std::string> segments;
  std::size_t pos = 0;
  while (pos <= rest.size()) {
    std::size_t slash = rest.find('/', pos);
    if (slash == std::string::npos) {
      slash = rest.size();
    }
    std::string segment = rest.substr(pos, slash - pos);
    if (segment == "." || segment.empty()) {
      // skip
    } else if (segment == "..") {
      if (!segments.empty()) {
        segments.pop_back();
      }
    } else {
      segments.push_back(std::move(segment));
    }
    if (slash == rest.size()) {
      break;
    }
    pos = slash + 1;
  }

  std::string out = "/";
  for (std::size_t i = 0; i < segments.size(); ++i) {
    if (i != 0) {
      out.push_back('/');
    }
    out += segments[i];
  }
  if (trailing_slash && !segments.empty()) {
    out.push_back('/');
  }
  out += query;
  return out;
}

} // namespace

bool resolve_redirect(const http_client::Url &base,
                      const std::string &location, std::string &out_url) {
  std::string loc = trim(location);
  if (loc.empty() || has_control(loc)) {
    return false;
  }
  const std::size_t fragment = loc.find('#');
  if (fragment != std::string::npos) {
    loc.erase(fragment);
  }

  const bool absolute_http = loc.rfind("http://", 0) == 0 ||
                             loc.rfind("https://", 0) == 0;
  if (!absolute_http && has_scheme(loc)) {
    return false;
  }

  std::string full;
  if (absolute_http) {
    full = loc;
  } else if (loc.rfind("//", 0) == 0) {
    full = std::string(base.https ? "https:" : "http:") + loc;
  } else if (loc.front() == '/') {
    full = origin_of(base) + loc;
  } else {
    std::string base_path = base.path;
    const std::size_t base_fragment = base_path.find('#');
    if (base_fragment != std::string::npos) {
      base_path.erase(base_fragment);
    }
    const std::size_t base_question = base_path.find('?');
    if (loc.front() == '?') {
      full = origin_of(base) +
             (base_question == std::string::npos
                  ? base_path
                  : base_path.substr(0, base_question)) +
             loc;
    } else {
      if (base_question != std::string::npos) {
        base_path.erase(base_question);
      }
      const std::size_t slash = base_path.rfind('/');
      const std::string directory =
          slash == std::string::npos ? "/" : base_path.substr(0, slash + 1);
      full = origin_of(base) + directory + loc;
    }
  }

  http_client::Url parsed;
  if (!http_client::isHttpUrl(full) || !http_client::parseUrl(full, parsed)) {
    return false;
  }
  parsed.path = normalize_path(parsed.path);
  out_url = origin_of(parsed) + parsed.path;
  return true;
}

} // namespace musicd::plugin::detail
