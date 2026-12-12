#include "providers/netease/api/cookie.h"

#include <charconv>
#include <cctype>
#include <cstdint>
#include <string>

namespace api_enhanced {
namespace {

std::string_view trim(std::string_view text) {
  while (!text.empty() &&
         std::isspace(static_cast<unsigned char>(text.front())) != 0) {
    text.remove_prefix(1);
  }
  while (!text.empty() &&
         std::isspace(static_cast<unsigned char>(text.back())) != 0) {
    text.remove_suffix(1);
  }
  return text;
}

bool equals_ignore_case(std::string_view left, std::string_view right) {
  if (left.size() != right.size()) {
    return false;
  }
  for (std::size_t i = 0; i < left.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(left[i])) !=
        std::tolower(static_cast<unsigned char>(right[i]))) {
      return false;
    }
  }
  return true;
}

} // namespace

std::vector<std::pair<std::string, std::string>>
parse_cookie(std::string_view cookie) {
  std::vector<std::pair<std::string, std::string>> out;
  while (!cookie.empty()) {
    const std::size_t semicolon = cookie.find(';');
    const std::string_view part =
        semicolon == std::string_view::npos ? cookie : cookie.substr(0, semicolon);
    const std::string_view trimmed = trim(part);
    const std::size_t equal = trimmed.find('=');
    if (equal != std::string_view::npos) {
      const std::string_view name = trim(trimmed.substr(0, equal));
      const std::string_view value = trim(trimmed.substr(equal + 1));
      if (!name.empty()) {
        out.emplace_back(std::string(name), std::string(value));
      }
    }
    if (semicolon == std::string_view::npos) {
      break;
    }
    cookie.remove_prefix(semicolon + 1);
  }
  return out;
}

bool parse_set_cookie(std::string_view line, std::string &name,
                      std::string &value, bool &remove) {
  name.clear();
  value.clear();
  remove = false;

  const std::size_t semicolon = line.find(';');
  const std::string_view first =
      semicolon == std::string_view::npos ? line : line.substr(0, semicolon);
  const std::string_view trimmed = trim(first);
  const std::size_t equal = trimmed.find('=');
  if (equal == std::string_view::npos) {
    return false;
  }
  const std::string_view parsed_name = trim(trimmed.substr(0, equal));
  if (parsed_name.empty()) {
    return false;
  }
  name.assign(parsed_name);
  value.assign(trim(trimmed.substr(equal + 1)));
  if (value.empty()) {
    remove = true;
  }

  std::string_view rest =
      semicolon == std::string_view::npos ? std::string_view{}
                                          : line.substr(semicolon + 1);
  while (!rest.empty()) {
    const std::size_t next = rest.find(';');
    const std::string_view part =
        next == std::string_view::npos ? rest : rest.substr(0, next);
    const std::string_view attr = trim(part);
    const std::size_t attr_equal = attr.find('=');
    if (attr_equal != std::string_view::npos) {
      const std::string_view key = trim(attr.substr(0, attr_equal));
      const std::string_view raw_value = trim(attr.substr(attr_equal + 1));
      if (equals_ignore_case(key, "max-age")) {
        std::int64_t seconds = 0;
        const auto parsed =
            std::from_chars(raw_value.data(),
                            raw_value.data() + raw_value.size(), seconds);
        if (parsed.ec == std::errc() &&
            parsed.ptr == raw_value.data() + raw_value.size() &&
            seconds <= 0) {
          remove = true;
        }
      }
    }
    if (next == std::string_view::npos) {
      break;
    }
    rest.remove_prefix(next + 1);
  }
  return true;
}

std::string merge_cookie(std::string_view current,
                         const std::vector<std::string> &set_cookie) {
  std::vector<std::pair<std::string, std::string>> pairs =
      parse_cookie(current);

  for (const std::string &line : set_cookie) {
    std::string name;
    std::string value;
    bool remove = false;
    if (!parse_set_cookie(line, name, value, remove)) {
      continue;
    }

    auto it = pairs.begin();
    while (it != pairs.end() && it->first != name) {
      ++it;
    }
    if (remove) {
      if (it != pairs.end()) {
        pairs.erase(it);
      }
      continue;
    }
    if (it == pairs.end()) {
      pairs.emplace_back(std::move(name), std::move(value));
    } else {
      it->second = std::move(value);
    }
  }

  std::string out;
  for (const auto &pair : pairs) {
    if (!out.empty()) {
      out += "; ";
    }
    out += pair.first;
    out.push_back('=');
    out += pair.second;
  }
  return out;
}

} // namespace api_enhanced
