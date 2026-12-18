#include "net/cookie_jar.h"

#include "net/http_client.h"

#include <curl/curl.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace http_client {
namespace {

std::string lower_ascii(std::string text) {
  for (char &ch : text) {
    const unsigned char u = static_cast<unsigned char>(ch);
    if (u >= 'A' && u <= 'Z') {
      ch = static_cast<char>(u - 'A' + 'a');
    }
  }
  return text;
}

std::string trim_ascii(std::string_view text) {
  std::size_t begin = 0;
  while (begin < text.size() &&
         (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\r' ||
          text[begin] == '\n')) {
    ++begin;
  }
  std::size_t end = text.size();
  while (end > begin &&
         (text[end - 1] == ' ' || text[end - 1] == '\t' ||
          text[end - 1] == '\r' || text[end - 1] == '\n')) {
    --end;
  }
  return std::string(text.substr(begin, end - begin));
}

bool starts_with_ci(std::string_view text, std::string_view prefix) {
  if (text.size() < prefix.size()) {
    return false;
  }
  for (std::size_t i = 0; i < prefix.size(); ++i) {
    const unsigned char a = static_cast<unsigned char>(text[i]);
    const unsigned char b = static_cast<unsigned char>(prefix[i]);
    if (std::tolower(a) != std::tolower(b)) {
      return false;
    }
  }
  return true;
}

bool ends_with(const std::string &text, const std::string &suffix) {
  return text.size() >= suffix.size() &&
         text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool contains_control_or_tab(std::string_view text) {
  for (const unsigned char c : text) {
    if (c <= 0x1F || c == 0x7F || c == '\t') {
      return true;
    }
  }
  return false;
}

std::string strip_query(std::string path) {
  const std::size_t cut = path.find_first_of("?#");
  if (cut != std::string::npos) {
    path.resize(cut);
  }
  return path;
}

// RFC 6265 5.1.4 default-path。
std::string default_cookie_path(const std::string &request_path) {
  if (request_path.empty() || request_path.front() != '/') {
    return "/";
  }
  const std::size_t slash = request_path.rfind('/');
  if (slash == 0 || slash == std::string::npos) {
    return "/";
  }
  return request_path.substr(0, slash);
}

std::string url_host(const Url &url) { return lower_ascii(url.host); }

std::string canonical_domain(const std::string &domain) {
  std::string normalized = lower_ascii(domain);
  if (!normalized.empty() && normalized.front() == '.') {
    normalized.erase(normalized.begin());
  }
  return normalized;
}

bool domain_matches(const std::string &host, const std::string &domain,
                    bool tailmatch) {
  const std::string normalized = canonical_domain(domain);
  if (normalized.empty()) {
    return false;
  }
  if (host == normalized) {
    return true;
  }
  return tailmatch && ends_with(host, "." + normalized);
}

bool path_matches(const std::string &request_path,
                  const std::string &cookie_path) {
  if (cookie_path.empty() || cookie_path.front() != '/') {
    return false;
  }
  if (request_path == cookie_path) {
    return true;
  }
  if (request_path.size() <= cookie_path.size() ||
      request_path.compare(0, cookie_path.size(), cookie_path) != 0) {
    return false;
  }
  if (cookie_path.back() == '/') {
    return true;
  }
  return request_path[cookie_path.size()] == '/';
}

struct NetscapeCookie {
  std::string domain;
  bool tailmatch = false;
  std::string path;
  bool secure = false;
  std::int64_t expires = 0; // 0 表示会话 cookie
  std::string name;
  std::string value;
  bool http_only = false;
};

bool parse_netscape_line(const std::string &raw, NetscapeCookie &out,
                         std::string &error) {
  std::string line = raw;
  if (!line.empty() && line.back() == '\r') {
    line.pop_back();
  }
  if (line.empty()) {
    error = "cookie 行不能为空";
    return false;
  }
  out = NetscapeCookie{};
  if (line.rfind("#HttpOnly_", 0) == 0) {
    out.http_only = true;
    line.erase(0, std::strlen("#HttpOnly_"));
  } else if (line.front() == '#') {
    error = "cookie 行不能是注释";
    return false;
  }

  // 7 个 tab 字段；value 允许为空，因此不能用只切 6 次就丢掉末尾。
  std::string fields[7];
  std::size_t field_index = 0;
  std::size_t start = 0;
  for (std::size_t i = 0; i <= line.size(); ++i) {
    if (i == line.size() || line[i] == '\t') {
      if (field_index >= 7) {
        error = "cookie 行字段过多";
        return false;
      }
      fields[field_index++] = line.substr(start, i - start);
      start = i + 1;
    }
  }
  if (field_index != 7) {
    error = "cookie 行必须是 7 个 tab 字段";
    return false;
  }

  out.domain = fields[0];
  if (out.domain.empty()) {
    error = "cookie domain 不能为空";
    return false;
  }
  const std::string tail = lower_ascii(fields[1]);
  if (tail == "true") {
    out.tailmatch = true;
  } else if (tail == "false") {
    out.tailmatch = false;
  } else {
    error = "cookie tailmatch 必须是 TRUE 或 FALSE";
    return false;
  }
  out.path = fields[2];
  if (out.path.empty() || out.path.front() != '/') {
    error = "cookie path 必须以 / 开头";
    return false;
  }
  const std::string secure = lower_ascii(fields[3]);
  if (secure == "true") {
    out.secure = true;
  } else if (secure == "false") {
    out.secure = false;
  } else {
    error = "cookie secure 必须是 TRUE 或 FALSE";
    return false;
  }
  if (fields[4].empty()) {
    error = "cookie expires 不能为空";
    return false;
  }
  std::int64_t expiry = 0;
  for (const char ch : fields[4]) {
    if (ch < '0' || ch > '9') {
      error = "cookie expires 必须是非负整数";
      return false;
    }
    if (expiry > (std::numeric_limits<std::int64_t>::max() - 9) / 10) {
      error = "cookie expires 超出范围";
      return false;
    }
    expiry = expiry * 10 + (ch - '0');
  }
  out.expires = expiry;
  out.name = fields[5];
  if (out.name.empty()) {
    error = "cookie name 不能为空";
    return false;
  }
  if (contains_control_or_tab(out.domain) ||
      contains_control_or_tab(out.path) ||
      contains_control_or_tab(out.name) ||
      contains_control_or_tab(fields[6])) {
    error = "cookie 字段包含非法控制字符";
    return false;
  }
  out.value = fields[6];
  return true;
}

std::string format_netscape_line(const NetscapeCookie &cookie) {
  std::string line;
  if (cookie.http_only) {
    line += "#HttpOnly_";
  }
  line += cookie.domain;
  line.push_back('\t');
  line += cookie.tailmatch ? "TRUE" : "FALSE";
  line.push_back('\t');
  line += cookie.path;
  line.push_back('\t');
  line += cookie.secure ? "TRUE" : "FALSE";
  line.push_back('\t');
  line += std::to_string(cookie.expires);
  line.push_back('\t');
  line += cookie.name;
  line.push_back('\t');
  line += cookie.value;
  return line;
}

bool valid_cookie_name(const std::string &name) {
  if (name.empty()) {
    return false;
  }
  for (const unsigned char c : name) {
    if (c <= 0x20 || c >= 0x7F) {
      return false;
    }
    const bool sep = c == '(' || c == ')' || c == '<' || c == '>' ||
                     c == '@' || c == ',' || c == ';' || c == ':' ||
                     c == '\\' || c == '"' || c == '/' || c == '[' ||
                     c == ']' || c == '?' || c == '=' || c == '{' ||
                     c == '}';
    if (sep) {
      return false;
    }
  }
  return true;
}

bool valid_cookie_value(const std::string &value) {
  for (const unsigned char c : value) {
    if ((c < 0x20 && c != '\t') || c == 0x7F) {
      return false;
    }
  }
  return true;
}

bool parse_set_cookie(const Url &url, const std::string &raw_header,
                      NetscapeCookie &out, std::string &error) {
  std::string text = trim_ascii(raw_header);
  if (starts_with_ci(text, "set-cookie:")) {
    text = trim_ascii(std::string_view(text).substr(11));
  }
  if (text.empty()) {
    error = "Set-Cookie 为空";
    return false;
  }

  const std::string host = url_host(url);
  std::string request_path = strip_query(url.path);
  if (request_path.empty()) {
    request_path = "/";
  }

  out = NetscapeCookie{};
  out.domain = host;
  out.tailmatch = false;
  out.path = default_cookie_path(request_path);

  bool has_max_age = false;
  std::int64_t max_age = 0;
  bool has_expires = false;
  std::time_t expires_time = 0;

  std::size_t start = 0;
  bool first = true;
  while (start <= text.size()) {
    const std::size_t semi = text.find(';', start);
    const std::string part =
        trim_ascii(std::string_view(text).substr(
            start, semi == std::string::npos ? std::string::npos : semi - start));
    if (first) {
      first = false;
      if (part.empty()) {
        error = "Set-Cookie 缺少 name=value";
        return false;
      }
      const std::size_t equal = part.find('=');
      if (equal == std::string::npos) {
        error = "Set-Cookie 缺少 =";
        return false;
      }
      const std::string name = trim_ascii(std::string_view(part).substr(0, equal));
      const std::string value =
          trim_ascii(std::string_view(part).substr(equal + 1));
      if (!valid_cookie_name(name)) {
        error = "Set-Cookie 名称非法";
        return false;
      }
      if (!valid_cookie_value(value)) {
        error = "Set-Cookie 值包含非法控制字符";
        return false;
      }
      out.name = name;
      out.value = value;
    } else if (!part.empty()) {
      const std::size_t equal = part.find('=');
      const std::string attr_name =
          lower_ascii(trim_ascii(std::string_view(part).substr(0, equal)));
      const std::string attr_value =
          equal == std::string::npos
              ? std::string()
              : trim_ascii(std::string_view(part).substr(equal + 1));
      if (attr_name == "domain") {
        if (attr_value.empty()) {
          continue;
        }
        const std::string domain = lower_ascii(attr_value);
        const std::string canonical = canonical_domain(domain);
        if (canonical.empty() || contains_control_or_tab(canonical) ||
            canonical.find_first_of(" \t\r\n") != std::string::npos) {
          error = "Set-Cookie Domain 非法";
          return false;
        }
        if (!domain_matches(host, canonical, true)) {
          error = "Set-Cookie Domain 与 URL 主机不匹配";
          return false;
        }
        out.domain = "." + canonical;
        out.tailmatch = true;
      } else if (attr_name == "path") {
        if (!attr_value.empty() && attr_value.front() == '/' &&
            !contains_control_or_tab(attr_value)) {
          out.path = attr_value;
        }
      } else if (attr_name == "secure") {
        out.secure = true;
      } else if (attr_name == "httponly") {
        out.http_only = true;
      } else if (attr_name == "max-age") {
        if (attr_value.empty()) {
          error = "Set-Cookie Max-Age 为空";
          return false;
        }
        std::int64_t parsed = 0;
        bool negative = false;
        std::size_t index = 0;
        if (attr_value[0] == '-' || attr_value[0] == '+') {
          negative = attr_value[0] == '-';
          index = 1;
        }
        if (index >= attr_value.size()) {
          error = "Set-Cookie Max-Age 非法";
          return false;
        }
        for (; index < attr_value.size(); ++index) {
          const char ch = attr_value[index];
          if (ch < '0' || ch > '9') {
            error = "Set-Cookie Max-Age 非法";
            return false;
          }
          if (parsed > (std::numeric_limits<std::int64_t>::max() - 9) / 10) {
            parsed = std::numeric_limits<std::int64_t>::max();
          } else {
            parsed = parsed * 10 + (ch - '0');
          }
        }
        max_age = negative ? -parsed : parsed;
        has_max_age = true;
      } else if (attr_name == "expires") {
        if (attr_value.empty()) {
          error = "Set-Cookie Expires 为空";
          return false;
        }
        const std::time_t parsed = curl_getdate(attr_value.c_str(), nullptr);
        if (parsed == static_cast<std::time_t>(-1)) {
          error = "Set-Cookie Expires 无法解析";
          return false;
        }
        expires_time = parsed;
        has_expires = true;
      }
    }
    if (semi == std::string::npos) {
      break;
    }
    start = semi + 1;
  }

  if (out.name.empty()) {
    error = "Set-Cookie 缺少 name=value";
    return false;
  }

  const std::time_t now = std::time(nullptr);
  if (has_max_age) {
    if (max_age <= 0) {
      out.expires = 1;
    } else if (max_age >
               std::numeric_limits<std::int64_t>::max() -
                   static_cast<std::int64_t>(now)) {
      out.expires = std::numeric_limits<std::int64_t>::max();
    } else {
      out.expires = static_cast<std::int64_t>(now) + max_age;
    }
  } else if (has_expires) {
    out.expires =
        expires_time <= 0 ? 1 : static_cast<std::int64_t>(expires_time);
  } else {
    out.expires = 0;
  }
  return true;
}

bool same_key(const NetscapeCookie &a, const NetscapeCookie &b) {
  return canonical_domain(a.domain) == canonical_domain(b.domain) &&
         a.path == b.path && a.name == b.name;
}

} // namespace

struct CookieJar::Impl {
  mutable std::mutex mutex;
  std::vector<NetscapeCookie> cookies;

  static bool expired_at(const NetscapeCookie &cookie, std::int64_t now) {
    return cookie.expires > 0 && cookie.expires <= now;
  }

  void prune_locked(std::int64_t now) {
    cookies.erase(std::remove_if(cookies.begin(), cookies.end(),
                                 [now](const NetscapeCookie &cookie) {
                                   return expired_at(cookie, now);
                                 }),
                  cookies.end());
  }

  void apply_locked(const NetscapeCookie &cookie, std::int64_t now) {
    auto it = std::find_if(cookies.begin(), cookies.end(),
                           [&cookie](const NetscapeCookie &existing) {
                             return same_key(existing, cookie);
                           });
    if (expired_at(cookie, now)) {
      if (it != cookies.end()) {
        cookies.erase(it);
      }
      return;
    }
    if (it != cookies.end()) {
      *it = cookie;
    } else {
      cookies.push_back(cookie);
    }
  }

  void apply_batch(const std::vector<NetscapeCookie> &batch) {
    const std::int64_t now = static_cast<std::int64_t>(std::time(nullptr));
    std::lock_guard<std::mutex> lock(mutex);
    prune_locked(now);
    for (const NetscapeCookie &cookie : batch) {
      apply_locked(cookie, now);
    }
  }
};

CookieJar::CookieJar() : impl_(std::make_unique<Impl>()) {}

CookieJar::~CookieJar() = default;

void CookieJar::clear() noexcept {
  try {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->cookies.clear();
  } catch (...) {
  }
}

bool CookieJar::dump(std::vector<std::string> &lines,
                     std::string &error) const {
  lines.clear();
  error.clear();
  try {
    const std::int64_t now = static_cast<std::int64_t>(std::time(nullptr));
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->prune_locked(now);
    lines.reserve(impl_->cookies.size());
    for (const NetscapeCookie &cookie : impl_->cookies) {
      lines.push_back(format_netscape_line(cookie));
    }
    return true;
  } catch (...) {
    error = "读取 cookie 失败";
    return false;
  }
}

bool CookieJar::load(const std::vector<std::string> &lines,
                     std::string &error) {
  error.clear();
  std::vector<NetscapeCookie> parsed;
  parsed.reserve(lines.size());
  for (const std::string &raw : lines) {
    std::string line = raw;
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (line.empty()) {
      continue;
    }
    if (line.front() == '#' && line.rfind("#HttpOnly_", 0) != 0) {
      continue;
    }
    NetscapeCookie cookie;
    std::string line_error;
    if (!parse_netscape_line(line, cookie, line_error)) {
      error = line_error;
      return false;
    }
    parsed.push_back(std::move(cookie));
  }
  impl_->apply_batch(parsed);
  return true;
}

bool CookieJar::set_cookie(const std::string &url, const std::string &header,
                           std::string &error) {
  error.clear();
  Url parsed;
  if (!isHttpUrl(url) || !parseUrl(url, parsed) || parsed.host.empty()) {
    error = "url 必须是有效的 http/https URL";
    return false;
  }

  std::vector<std::string> raw_lines;
  std::size_t start = 0;
  while (start <= header.size()) {
    const std::size_t newline = header.find('\n', start);
    std::string line = header.substr(
        start, newline == std::string::npos ? std::string::npos : newline - start);
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    const std::string trimmed = trim_ascii(line);
    if (!trimmed.empty()) {
      raw_lines.push_back(trimmed);
    }
    if (newline == std::string::npos) {
      break;
    }
    start = newline + 1;
  }
  if (raw_lines.empty()) {
    error = "Set-Cookie 为空";
    return false;
  }

  std::vector<NetscapeCookie> parsed_cookies;
  parsed_cookies.reserve(raw_lines.size());
  for (const std::string &line : raw_lines) {
    NetscapeCookie cookie;
    if (!parse_set_cookie(parsed, line, cookie, error)) {
      return false;
    }
    parsed_cookies.push_back(std::move(cookie));
  }
  impl_->apply_batch(parsed_cookies);
  return true;
}

void CookieJar::absorb(const std::string &url,
                       const std::vector<std::string> &headers) noexcept {
  try {
    if (headers.empty()) {
      return;
    }
    Url parsed;
    if (!isHttpUrl(url) || !parseUrl(url, parsed) || parsed.host.empty()) {
      return;
    }
    std::vector<NetscapeCookie> parsed_cookies;
    parsed_cookies.reserve(headers.size());
    for (const std::string &raw : headers) {
      std::size_t start = 0;
      while (start <= raw.size()) {
        const std::size_t newline = raw.find('\n', start);
        std::string line = raw.substr(
            start,
            newline == std::string::npos ? std::string::npos : newline - start);
        const std::string trimmed = trim_ascii(line);
        if (!trimmed.empty()) {
          NetscapeCookie cookie;
          std::string ignored;
          if (parse_set_cookie(parsed, trimmed, cookie, ignored)) {
            parsed_cookies.push_back(std::move(cookie));
          }
        }
        if (newline == std::string::npos) {
          break;
        }
        start = newline + 1;
      }
    }
    if (!parsed_cookies.empty()) {
      impl_->apply_batch(parsed_cookies);
    }
  } catch (...) {
  }
}

bool CookieJar::cookie_header(const std::string &url, std::string &header,
                              std::string &error) const {
  header.clear();
  error.clear();
  Url parsed;
  if (!isHttpUrl(url) || !parseUrl(url, parsed) || parsed.host.empty()) {
    error = "url 必须是有效的 http/https URL";
    return false;
  }
  const std::string host = url_host(parsed);
  std::string path = strip_query(parsed.path);
  if (path.empty()) {
    path = "/";
  }

  try {
    const std::int64_t now = static_cast<std::int64_t>(std::time(nullptr));
    std::vector<NetscapeCookie> matched;
    {
      std::lock_guard<std::mutex> lock(impl_->mutex);
      impl_->prune_locked(now);
      matched.reserve(impl_->cookies.size());
      for (const NetscapeCookie &cookie : impl_->cookies) {
        if (!domain_matches(host, cookie.domain, cookie.tailmatch)) {
          continue;
        }
        if (!path_matches(path, cookie.path)) {
          continue;
        }
        if (cookie.secure && !parsed.https) {
          continue;
        }
        matched.push_back(cookie);
      }
    }
    std::stable_sort(matched.begin(), matched.end(),
                     [](const NetscapeCookie &a, const NetscapeCookie &b) {
                       return a.path.size() > b.path.size();
                     });
    bool first = true;
    for (const NetscapeCookie &cookie : matched) {
      if (!first) {
        header += "; ";
      }
      first = false;
      header += cookie.name;
      header.push_back('=');
      header += cookie.value;
    }
    return true;
  } catch (...) {
    header.clear();
    error = "读取 cookie 失败";
    return false;
  }
}

} // namespace http_client
