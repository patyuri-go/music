#include "core/config.h"

#include <json/json.h>

#include "core/json_util.h"

#include <cstdlib>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace config {
namespace {

Config g_config;
bool g_loaded = false;

// 网易云实体引用由 api-enhanced 的常量生成，库 id 不能改成别的值。
constexpr const char *kNeteaseLibraryId = "netease-main";

std::string envValue(const char *key) {
  const char *value = std::getenv(key);
  return value == nullptr ? std::string{} : std::string{value};
}

int toInt(const std::string &text, const std::string &source) {
  try {
    std::size_t used = 0;
    const long long value = std::stoll(text, &used);
    if (used != text.size()) {
      throw std::invalid_argument("trailing characters");
    }
    return static_cast<int>(value);
  } catch (const std::exception &) {
    throw std::runtime_error(source + " 不是合法整数: " + text);
  }
}

bool toBool(const std::string &text, const std::string &source) {
  if (text == "1" || text == "true" || text == "TRUE") {
    return true;
  }
  if (text == "0" || text == "false" || text == "FALSE") {
    return false;
  }
  throw std::runtime_error(source + " 不是合法布尔值: " + text);
}

// 逗号分隔的 library_id 列表（环境变量用）。空项被丢弃。
std::vector<std::string> toIdVector(const std::string &text) {
  std::vector<std::string> out;
  std::size_t start = 0;
  while (start <= text.size()) {
    const std::size_t comma = text.find(',', start);
    std::string part = (comma == std::string::npos)
                           ? text.substr(start)
                           : text.substr(start, comma - start);
    const std::size_t first = part.find_first_not_of(" \t\r\n");
    const std::size_t last = part.find_last_not_of(" \t\r\n");
    if (first != std::string::npos) {
      part = part.substr(first, last - first + 1);
    } else {
      part.clear();
    }
    if (!part.empty()) {
      out.push_back(std::move(part));
    }
    if (comma == std::string::npos) {
      break;
    }
    start = comma + 1;
  }
  return out;
}

bool known_aspect(const std::string &aspect) {
  return aspect == "metadata" || aspect == "lyrics" || aspect == "stream" ||
         aspect == "artwork" || aspect == "search";
}

void check_library_id(const std::string &id, const std::string &what) {
  if (id.empty()) {
    throw std::runtime_error(what + " 的 id 不能为空");
  }
  if (id.find(':') != std::string::npos || id.find('|') != std::string::npos ||
      id.find('=') != std::string::npos) {
    throw std::runtime_error(what + " 的 id 不能包含 ':' '|' '=': " + id);
  }
}

// 组装工厂可解析的配置块。
//
// 不是配置文件里的字节原文：环境变量与命令行覆盖已经落在结构体上，这里把
// 「最终生效值」序列化出来，工厂因此不需要再读全局配置，也不会绕开优先级。
std::string local_options_json(const LocalLibraryConfig &cfg) {
  Json::Value json(Json::objectValue);
  json["type"] = "local";
  json["id"] = cfg.id;
  json["follow_symlinks"] = cfg.follow_symlinks;
  json["playlist_dir"] = cfg.playlist_dir.string();
  json["metadata_ttl_ms"] = cfg.metadata_ttl_ms;
  json["storage_host"] = cfg.storage_host;
  json["storage_port"] = cfg.storage_port;
  json["storage_scheme"] = cfg.storage_scheme;
  json["storage_token"] = cfg.storage_token;
  json["storage_timeout_ms"] = cfg.storage_timeout_ms;
  json["storage_max_concurrent"] = cfg.storage_max_concurrent;
  json["storage_workers"] = cfg.storage_workers;
  return json_util::dump(json);
}

std::string netease_options_json(const NeteaseConfig &cfg) {
  Json::Value json(Json::objectValue);
  json["type"] = "netease";
  json["id"] = cfg.id;
  json["enabled"] = cfg.enabled;
  json["api_base"] = cfg.api_base;
  json["cookie"] = cfg.cookie;
  json["default_level"] = cfg.default_level;
  json["uid"] = cfg.uid;
  json["timeout_ms"] = cfg.timeout_ms;
  json["metadata_ttl_ms"] = cfg.metadata_ttl_ms;
  json["max_concurrency"] = cfg.max_concurrency;
  json["min_request_interval_ms"] = cfg.min_request_interval_ms;
  json["real_ip"] = cfg.real_ip;
  return json_util::dump(json);
}

void refresh_netease_options_json(NeteaseConfig &cfg) {
  cfg.options_json = netease_options_json(cfg);
}

} // namespace

const Config &get() {
  if (!g_loaded) {
    load();
  }
  return g_config;
}

const Config &load(const std::string &file) {
  Config loaded;

  // 网易云：环境变量是最低优先级的一层，先落默认值，随后被 config.json 覆盖，
  // 最后被命令行覆盖（见 setNetease*）。这样优先级天然是 CLI > 文件 > 环境变量。
  if (const std::string value = envValue("NETEASE_ENABLED"); !value.empty()) {
    loaded.netease.enabled = toBool(value, "NETEASE_ENABLED");
  }
  if (const std::string value = envValue("NETEASE_API_BASE"); !value.empty()) {
    loaded.netease.api_base = value;
  }
  if (const std::string value = envValue("NETEASE_COOKIE"); !value.empty()) {
    loaded.netease.cookie = value;
  }
  if (const std::string value = envValue("NETEASE_DEFAULT_LEVEL");
      !value.empty()) {
    loaded.netease.default_level = value;
  }
  if (const std::string value = envValue("NETEASE_UID"); !value.empty()) {
    loaded.netease.uid = value;
  }
  if (const std::string value = envValue("NETEASE_TIMEOUT_MS"); !value.empty()) {
    loaded.netease.timeout_ms = toInt(value, "NETEASE_TIMEOUT_MS");
  }
  if (const std::string value = envValue("NETEASE_METADATA_TTL_MS");
      !value.empty()) {
    loaded.netease.metadata_ttl_ms = toInt(value, "NETEASE_METADATA_TTL_MS");
  }
  if (const std::string value = envValue("NETEASE_MAX_CONCURRENCY");
      !value.empty()) {
    loaded.netease.max_concurrency = toInt(value, "NETEASE_MAX_CONCURRENCY");
  }
  if (const std::string value = envValue("NETEASE_MIN_REQUEST_INTERVAL_MS");
      !value.empty()) {
    loaded.netease.min_request_interval_ms =
        toInt(value, "NETEASE_MIN_REQUEST_INTERVAL_MS");
  }
  if (const std::string value = envValue("NETEASE_REAL_IP"); !value.empty()) {
    loaded.netease.real_ip = value;
  }

  std::ifstream input(file);
  if (input.is_open()) {
    std::stringstream buffer;
    buffer << input.rdbuf();
    auto parsed = json_util::parse(buffer.str());
    if (!parsed) {
      throw std::runtime_error("配置文件不是合法 JSON: " + file);
    }
    const Json::Value &json = *parsed;
    if (json.isMember("db")) {
      const auto &dbc = json["db"];
      // 段名大小写不敏感：PostgreSQL / postgresql / postgres 都接受。
      const char *pgKey = nullptr;
      if (dbc.isMember("PostgreSQL")) {
        pgKey = "PostgreSQL";
      } else if (dbc.isMember("postgresql")) {
        pgKey = "postgresql";
      } else if (dbc.isMember("postgres")) {
        pgKey = "postgres";
      }
      if (pgKey != nullptr) {
        const auto &pgc = dbc[pgKey];
        if (pgc.isMember("url")) {
          loaded.database.postgres.url = pgc["url"].asString();
        }
        if (pgc.isMember("user")) {
          loaded.database.postgres.user = pgc["user"].asString();
        }
        if (pgc.isMember("password")) {
          loaded.database.postgres.password = pgc["password"].asString();
        }
        if (pgc.isMember("dbname")) {
          loaded.database.postgres.dbname = pgc["dbname"].asString();
        }
        if (pgc.isMember("password_env")) {
          loaded.database.postgres.password_env = pgc["password_env"].asString();
        }
        if (pgc.isMember("sslmode")) {
          loaded.database.postgres.sslmode = pgc["sslmode"].asString();
        }
        if (pgc.isMember("connect_timeout_seconds")) {
          loaded.database.postgres.connect_timeout_seconds =
              static_cast<int>(pgc["connect_timeout_seconds"].asInt64());
        }
      }
    }
    
    if (json.isMember("static_dir")) {
      loaded.static_dir = json["static_dir"].asString();
    }
    if (json.isMember("main_port")) {
      loaded.port = static_cast<int>(json["main_port"].asInt64());
    }
    if (json.isMember("page_size")) {
      loaded.page_size = static_cast<int>(json["page_size"].asInt64());
    }
    if (json.isMember("transcode")) {
      const auto &tc = json["transcode"];
      if (tc.isMember("enabled")) {
        loaded.transcode_enabled = tc["enabled"].asBool();
      }
    }
    if (json.isMember("jellyfin")) {
      const auto &jf = json["jellyfin"];
      if (jf.isMember("enabled")) {
        loaded.jellyfin_enabled = jf["enabled"].asBool();
      }
      if (jf.isMember("port")) {
        loaded.jellyfin_port = static_cast<int>(jf["port"].asInt64());
      }
      if (jf.isMember("server_name")) {
        loaded.jellyfin_server_name = jf["server_name"].asString();
      }
    }
    if (json.isMember("subsonic")) {
      const auto &sc = json["subsonic"];
      if (sc.isMember("enabled")) {
        loaded.subsonic.enabled = sc["enabled"].asBool();
      }
      if (sc.isMember("port")) {
        loaded.subsonic.port = static_cast<int>(sc["port"].asInt64());
      }
      if (sc.isMember("server_name")) {
        loaded.subsonic.server_name = sc["server_name"].asString();
      }
      if (sc.isMember("default_page_size")) {
        loaded.subsonic.default_page_size =
            static_cast<int>(sc["default_page_size"].asInt64());
      }
      if (sc.isMember("log_requests")) {
        loaded.subsonic.log_requests = sc["log_requests"].asBool();
      }
      if (sc.isMember("cors_allow_origin")) {
        loaded.subsonic.cors_allow_origin = sc["cors_allow_origin"].asString();
      }
    }
    if (json.isMember("image_cache")) {
      const auto &cache = json["image_cache"];
      if (cache.isMember("enabled")) {
        loaded.image_cache.enabled = cache["enabled"].asBool();
      }
      if (cache.isMember("dir")) {
        loaded.image_cache.dir = cache["dir"].asString();
      }
      if (cache.isMember("max_bytes")) {
        const long long value = cache["max_bytes"].asInt64();
        if (value >= 0) {
          loaded.image_cache.max_bytes =
              static_cast<std::uintmax_t>(value);
        }
      }
      if (cache.isMember("revalidate_interval_ms")) {
        loaded.image_cache.revalidate_interval_ms =
            cache["revalidate_interval_ms"].asInt64();
      }
      if (cache.isMember("revalidate_workers")) {
        loaded.image_cache.revalidate_workers =
            static_cast<int>(cache["revalidate_workers"].asInt64());
      }
      if (cache.isMember("revalidate_queue_capacity")) {
        loaded.image_cache.revalidate_queue_capacity =
            cache["revalidate_queue_capacity"].asInt64();
      }
      if (cache.isMember("gc_interval_seconds")) {
        loaded.image_cache.gc_interval_seconds =
            static_cast<int>(cache["gc_interval_seconds"].asInt64());
      }
    }
    if (json.isMember("http_stream")) {
      const auto &stream = json["http_stream"];
      if (stream.isMember("audio_workers")) {
        loaded.http_stream.audio_workers =
            static_cast<int>(stream["audio_workers"].asInt64());
      }
      if (stream.isMember("audio_queue")) {
        loaded.http_stream.audio_queue =
            static_cast<int>(stream["audio_queue"].asInt64());
      }
      if (stream.isMember("image_workers")) {
        loaded.http_stream.image_workers =
            static_cast<int>(stream["image_workers"].asInt64());
      }
      if (stream.isMember("image_queue")) {
        loaded.http_stream.image_queue =
            static_cast<int>(stream["image_queue"].asInt64());
      }
      if (stream.isMember("send_timeout_ms")) {
        loaded.http_stream.send_timeout_ms =
            static_cast<int>(stream["send_timeout_ms"].asInt64());
      }
      if (stream.isMember("setup_timeout_ms")) {
        loaded.http_stream.setup_timeout_ms =
            static_cast<int>(stream["setup_timeout_ms"].asInt64());
      }
      if (stream.isMember("upstream_buffer_bytes")) {
        loaded.http_stream.upstream_buffer_bytes =
            static_cast<int>(stream["upstream_buffer_bytes"].asInt64());
      }
    }

    if (json.isMember("http_api_pool")) {
      const auto &pool = json["http_api_pool"];
      if (pool.isMember("request_timeout_ms")) {
        loaded.http_api_pool.request_timeout_ms =
            static_cast<int>(pool["request_timeout_ms"].asInt64());
      }
      if (pool.isMember("request_workers")) {
        loaded.http_api_pool.request_workers =
            static_cast<int>(pool["request_workers"].asInt64());
      }
      if (pool.isMember("request_queue")) {
        loaded.http_api_pool.request_queue =
            static_cast<int>(pool["request_queue"].asInt64());
      }
    }

    // 媒体库：本地库只允许一个；网易云库最多一个；出现未知 type 直接报错。
    if (json.isMember("libraries")) {
      const auto &libs = json["libraries"];
      if (!libs.isArray()) {
        throw std::runtime_error("libraries 必须是数组");
      }
      int local_count = 0;
      int netease_count = 0;
      for (const auto &item : libs) {
        if (!item.isObject()) {
          throw std::runtime_error("libraries 的每一项必须是对象");
        }
        const std::string type =
            item.isMember("type") ? std::string(item["type"].asString()) : std::string{};
        const std::string id =
            item.isMember("id") ? std::string(item["id"].asString()) : std::string{};
        if (type == "local") {
          if (++local_count > 1) {
            throw std::runtime_error("libraries 只允许一个 type=local 的本地库");
          }
          if (!id.empty()) {
            loaded.local.id = id;
          }
          if (item.isMember("follow_symlinks")) {
            loaded.local.follow_symlinks = item["follow_symlinks"].asBool();
          }
          if (item.isMember("storage_host")) {
            loaded.local.storage_host = item["storage_host"].asString();
          }
          if (item.isMember("storage_port")) {
            loaded.local.storage_port =
                static_cast<int>(item["storage_port"].asInt64());
          }
          if (item.isMember("storage_scheme")) {
            loaded.local.storage_scheme = item["storage_scheme"].asString();
          }
          if (item.isMember("storage_token")) {
            loaded.local.storage_token = item["storage_token"].asString();
          }
          if (item.isMember("storage_timeout_ms")) {
            loaded.local.storage_timeout_ms =
                static_cast<int>(item["storage_timeout_ms"].asInt64());
          }
          if (item.isMember("storage_max_concurrent")) {
            loaded.local.storage_max_concurrent =
                static_cast<int>(item["storage_max_concurrent"].asInt64());
          }
          if (item.isMember("storage_workers")) {
            loaded.local.storage_workers =
                static_cast<int>(item["storage_workers"].asInt64());
          }
          if (item.isMember("playlist_dir")) {
            loaded.local.playlist_dir = item["playlist_dir"].asString();
          }
          if (item.isMember("metadata_ttl_ms")) {
            loaded.local.metadata_ttl_ms =
                static_cast<int>(item["metadata_ttl_ms"].asInt64());
          }
        } else if (type == "netease") {
          if (++netease_count > 1) {
            throw std::runtime_error("libraries 最多允许一个 type=netease 的库");
          }
          // 出现在 libraries 里即视为启用，除非显式 enabled=false。
          loaded.netease.enabled = true;
          if (!id.empty()) {
            loaded.netease.id = id;
          }
          if (item.isMember("enabled")) {
            loaded.netease.enabled = item["enabled"].asBool();
          }
          if (item.isMember("api_base")) {
            loaded.netease.api_base = item["api_base"].asString();
          }
          if (item.isMember("cookie")) {
            loaded.netease.cookie = item["cookie"].asString();
          }
          if (item.isMember("default_level")) {
            loaded.netease.default_level = item["default_level"].asString();
          }
          if (item.isMember("uid")) {
            const auto &uid = item["uid"];
            // uid 在 JSON 里可能是数字或字符串，两种都接受。
            if (uid.isNumeric()) {
              loaded.netease.uid = std::to_string(uid.asInt64());
            } else if (uid.isString()) {
              loaded.netease.uid = uid.asString();
            }
          }
          if (item.isMember("timeout_ms")) {
            loaded.netease.timeout_ms =
                static_cast<int>(item["timeout_ms"].asInt64());
          }
          if (item.isMember("metadata_ttl_ms")) {
            loaded.netease.metadata_ttl_ms =
                static_cast<int>(item["metadata_ttl_ms"].asInt64());
          }
          if (item.isMember("max_concurrency")) {
            loaded.netease.max_concurrency =
                static_cast<int>(item["max_concurrency"].asInt64());
          }
          if (item.isMember("min_request_interval_ms")) {
            loaded.netease.min_request_interval_ms =
                static_cast<int>(item["min_request_interval_ms"].asInt64());
          }
          if (item.isMember("real_ip")) {
            loaded.netease.real_ip = item["real_ip"].asString();
          }
        } else {
          throw std::runtime_error("libraries 存在未知 type: " + type +
                                   "（只支持 local / netease）");
        }
      }
      if (local_count == 0) {
        throw std::runtime_error("libraries 必须包含一个 type=local 的本地库");
      }
    }

    // 方面优先级：[{ "aspect": "metadata", "priority": ["local-main", ...] }]
    if (json.isMember("library_priority")) {
      const auto &lp = json["library_priority"];
      if (!lp.isArray()) {
        throw std::runtime_error("library_priority 必须是数组");
      }
      loaded.library_priority.clear();
      for (const auto &item : lp) {
        if (!item.isObject()) {
          throw std::runtime_error(
              "library_priority 的每一项必须是 {aspect, priority} 对象");
        }
        LibraryPriorityConfig entry;
        if (item.isMember("aspect")) {
          entry.aspect = item["aspect"].asString();
        }
        if (entry.aspect.empty()) {
          throw std::runtime_error("library_priority 项缺少 aspect");
        }
        if (item.isMember("priority")) {
          const auto &ids = item["priority"];
          if (!ids.isArray()) {
            throw std::runtime_error("library_priority.priority 必须是数组: " +
                                     entry.aspect);
          }
          for (const auto &value : ids) {
            if (value.isString() &&
                !std::string(value.asString()).empty()) {
              entry.library_ids.push_back(std::string(value.asString()));
            }
          }
        }
        loaded.library_priority.push_back(std::move(entry));
      }
    }
  }
  // 文件不存在属正常情况：保留内置默认值，保证零配置可启动。

  
  const std::string staticDir = envValue("MUSIC_STATIC_DIR");
  if (!staticDir.empty()) {
    loaded.static_dir = staticDir;
  }
  const std::string port = envValue("MUSIC_PORT");
  if (!port.empty()) {
    loaded.port = toInt(port, "MUSIC_PORT");
  }
  const std::string pageSize = envValue("MUSIC_PAGE_SIZE");
  if (!pageSize.empty()) {
    loaded.page_size = toInt(pageSize, "MUSIC_PAGE_SIZE");
  }
  const std::string follow = envValue("MUSIC_FOLLOW_SYMLINKS");
  if (!follow.empty()) {
    loaded.local.follow_symlinks = toBool(follow, "MUSIC_FOLLOW_SYMLINKS");
  }
  const std::string transcode = envValue("MUSIC_TRANSCODE");
  if (!transcode.empty()) {
    loaded.transcode_enabled = toBool(transcode, "MUSIC_TRANSCODE");
  }
  const std::string jfEnabled = envValue("MUSIC_JELLYFIN_ENABLED");
  if (!jfEnabled.empty()) {
    loaded.jellyfin_enabled = toBool(jfEnabled, "MUSIC_JELLYFIN_ENABLED");
  }
  const std::string jfPort = envValue("MUSIC_JELLYFIN_PORT");
  if (!jfPort.empty()) {
    loaded.jellyfin_port = toInt(jfPort, "MUSIC_JELLYFIN_PORT");
  }
  const std::string jfName = envValue("MUSIC_JELLYFIN_NAME");
  if (!jfName.empty()) {
    loaded.jellyfin_server_name = jfName;
  }
  const std::string scEnabled = envValue("MUSIC_SUBSONIC_ENABLED");
  if (!scEnabled.empty()) {
    loaded.subsonic.enabled = toBool(scEnabled, "MUSIC_SUBSONIC_ENABLED");
  }
  const std::string scPort = envValue("MUSIC_SUBSONIC_PORT");
  if (!scPort.empty()) {
    loaded.subsonic.port = toInt(scPort, "MUSIC_SUBSONIC_PORT");
  }
  const std::string scLog = envValue("MUSIC_SUBSONIC_LOG_REQUESTS");
  if (!scLog.empty()) {
    loaded.subsonic.log_requests = toBool(scLog, "MUSIC_SUBSONIC_LOG_REQUESTS");
  }
  // 允许显式置空以关闭 CORS，所以不判 empty()。
  const std::string scCors = envValue("MUSIC_SUBSONIC_CORS_ALLOW_ORIGIN");
  if (std::getenv("MUSIC_SUBSONIC_CORS_ALLOW_ORIGIN") != nullptr) {
    loaded.subsonic.cors_allow_origin = scCors;
  }
  const std::string playlistDir = envValue("MUSIC_PLAYLIST_DIR");
  if (!playlistDir.empty()) {
    loaded.local.playlist_dir = playlistDir;
  }

  if (loaded.port <= 0 || loaded.port > 65535) {
    throw std::runtime_error("main_port 超出范围 (1-65535): " +
                             std::to_string(loaded.port));
  }
  if (loaded.jellyfin_enabled &&
      (loaded.jellyfin_port <= 0 || loaded.jellyfin_port > 65535)) {
    throw std::runtime_error("jellyfin.port 超出范围 (1-65535): " +
                             std::to_string(loaded.jellyfin_port));
  }
  if (loaded.subsonic.enabled) {
    if (loaded.subsonic.port <= 0 || loaded.subsonic.port > 65535) {
      throw std::runtime_error("subsonic.port 超出范围 (1-65535): " +
                               std::to_string(loaded.subsonic.port));
    }
    if (loaded.subsonic.port == loaded.port ||
        (loaded.jellyfin_enabled &&
         loaded.subsonic.port == loaded.jellyfin_port)) {
      throw std::runtime_error("subsonic.port 与其它监听端口冲突: " +
                               std::to_string(loaded.subsonic.port));
    }
  }
  if (loaded.subsonic.default_page_size <= 0 ||
      loaded.subsonic.default_page_size > 500) {
    throw std::runtime_error("subsonic.default_page_size 超出范围 (1-500): " +
                             std::to_string(loaded.subsonic.default_page_size));
  }
  if (loaded.page_size <= 0) {
    throw std::runtime_error("page_size 必须为正数: " +
                             std::to_string(loaded.page_size));
  }
  check_library_id(loaded.local.id, "本地库");
  if (loaded.local.metadata_ttl_ms < 0) {
    throw std::runtime_error("本地库 metadata_ttl_ms 不能为负数");
  }
  if (loaded.local.storage_host.empty() ||
      loaded.local.storage_host.find('/') != std::string::npos ||
      loaded.local.storage_host.find(':') != std::string::npos) {
    throw std::runtime_error(
        "本地库 storage_host 必须是裸主机名/IP（不带 scheme、端口、路径）: " +
        loaded.local.storage_host);
  }
  if (loaded.local.storage_port <= 0 || loaded.local.storage_port > 65535) {
    throw std::runtime_error("本地库 storage_port 超出范围 (1-65535): " +
                             std::to_string(loaded.local.storage_port));
  }
  if (loaded.local.storage_scheme != "http" &&
      loaded.local.storage_scheme != "https") {
    throw std::runtime_error("本地库 storage_scheme 只能是 http 或 https: " +
                             loaded.local.storage_scheme);
  }
  if (loaded.local.storage_timeout_ms <= 0) {
    throw std::runtime_error("本地库 storage_timeout_ms 必须为正数: " +
                             std::to_string(loaded.local.storage_timeout_ms));
  }
  if (loaded.local.storage_max_concurrent < 1 ||
      loaded.local.storage_max_concurrent > 128) {
    throw std::runtime_error(
        "本地库 storage_max_concurrent 超出范围 (1-128): " +
        std::to_string(loaded.local.storage_max_concurrent));
  }
  if (loaded.local.storage_workers < 1 ||
      loaded.local.storage_workers > 64) {
    throw std::runtime_error("本地库 storage_workers 超出范围 (1-64): " +
                             std::to_string(loaded.local.storage_workers));
  }
  if (loaded.image_cache.dir.empty()) {
    throw std::runtime_error("image_cache.dir 不能为空");
  }
  if (loaded.image_cache.revalidate_interval_ms < 0) {
    throw std::runtime_error("image_cache.revalidate_interval_ms 不能为负数");
  }
  if (loaded.image_cache.revalidate_workers < 0) {
    throw std::runtime_error("image_cache.revalidate_workers 不能为负数");
  }
  if (loaded.image_cache.revalidate_queue_capacity < 0) {
    throw std::runtime_error(
        "image_cache.revalidate_queue_capacity 不能为负数");
  }
  if (loaded.image_cache.gc_interval_seconds < 1) {
    throw std::runtime_error("image_cache.gc_interval_seconds 必须为正数");
  }
  if (loaded.http_stream.audio_workers < 1 ||
      loaded.http_stream.audio_workers > 64) {
    throw std::runtime_error(
        "http_stream.audio_workers 超出范围 (1-64): " +
        std::to_string(loaded.http_stream.audio_workers));
  }
  if (loaded.http_stream.audio_queue < 1 ||
      loaded.http_stream.audio_queue > 10000) {
    throw std::runtime_error(
        "http_stream.audio_queue 超出范围 (1-10000): " +
        std::to_string(loaded.http_stream.audio_queue));
  }
  if (loaded.http_stream.image_workers < 1 ||
      loaded.http_stream.image_workers > 32) {
    throw std::runtime_error(
        "http_stream.image_workers 超出范围 (1-32): " +
        std::to_string(loaded.http_stream.image_workers));
  }
  if (loaded.http_stream.image_queue < 1 ||
      loaded.http_stream.image_queue > 10000) {
    throw std::runtime_error(
        "http_stream.image_queue 超出范围 (1-10000): " +
        std::to_string(loaded.http_stream.image_queue));
  }
  if (loaded.http_stream.send_timeout_ms < 1 ||
      loaded.http_stream.send_timeout_ms > 600000) {
    throw std::runtime_error(
        "http_stream.send_timeout_ms 超出范围 (1-600000): " +
        std::to_string(loaded.http_stream.send_timeout_ms));
  }
  if (loaded.http_stream.setup_timeout_ms < 0 ||
      loaded.http_stream.setup_timeout_ms > 600000) {
    throw std::runtime_error(
        "http_stream.setup_timeout_ms 超出范围 (0-600000): " +
        std::to_string(loaded.http_stream.setup_timeout_ms));
  }
  if (loaded.http_stream.upstream_buffer_bytes < 64 * 1024 ||
      loaded.http_stream.upstream_buffer_bytes > 256 * 1024 * 1024) {
    throw std::runtime_error(
        "http_stream.upstream_buffer_bytes 超出范围 (65536-268435456): " +
        std::to_string(loaded.http_stream.upstream_buffer_bytes));
  }
  if (loaded.http_api_pool.request_timeout_ms < 0 ||
      loaded.http_api_pool.request_timeout_ms > 600000) {
    throw std::runtime_error(
        "http_api_pool.request_timeout_ms 超出范围 (0-600000): " +
        std::to_string(loaded.http_api_pool.request_timeout_ms));
  }
  if (loaded.http_api_pool.request_workers < 1 ||
      loaded.http_api_pool.request_workers > 64) {
    throw std::runtime_error(
        "http_api_pool.request_workers 超出范围 (1-64): " +
        std::to_string(loaded.http_api_pool.request_workers));
  }
  if (loaded.http_api_pool.request_queue < 1 ||
      loaded.http_api_pool.request_queue > 10000) {
    throw std::runtime_error(
        "http_api_pool.request_queue 超出范围 (1-10000): " +
        std::to_string(loaded.http_api_pool.request_queue));
  }
  if (loaded.netease.id != kNeteaseLibraryId) {
    throw std::runtime_error(
        std::string("netease 库 id 必须是 ") + kNeteaseLibraryId +
        "（实体引用由 api-enhanced 生成）: " + loaded.netease.id);
  }
  if (loaded.netease.timeout_ms <= 0) {
    throw std::runtime_error("netease.timeout_ms 必须为正数: " +
                             std::to_string(loaded.netease.timeout_ms));
  }
  if (loaded.netease.metadata_ttl_ms < 0) {
    throw std::runtime_error("netease.metadata_ttl_ms 不能为负数");
  }
  if (loaded.netease.max_concurrency < 1 ||
      loaded.netease.max_concurrency > 64) {
    throw std::runtime_error("netease.max_concurrency 超出范围 (1-64): " +
                             std::to_string(loaded.netease.max_concurrency));
  }
  if (loaded.netease.min_request_interval_ms < 0) {
    throw std::runtime_error("netease.min_request_interval_ms 不能为负数");
  }
  if (loaded.netease.min_request_interval_ms > 60000) {
    throw std::runtime_error(
        "netease.min_request_interval_ms 超出范围 (0-60000): " +
        std::to_string(loaded.netease.min_request_interval_ms));
  }
  if (loaded.netease.enabled && loaded.netease.api_base.empty()) {
    throw std::runtime_error("netease.api_base 不能为空");
  }
  if (loaded.netease.enabled) {
    const std::string &base = loaded.netease.api_base;
    const bool http = base.rfind("http://", 0) == 0;
    const bool https = base.rfind("https://", 0) == 0;
    if (!http && !https) {
      throw std::runtime_error("netease.api_base 必须是 http(s) URL: " + base);
    }
  }

  // 优先级：aspect 必须已知且不重复；同一条里不允许空项与重复项——
  // 重复会让同一库落进两个 tier，排序结果取决于遍历顺序，属于静默错乱。
  {
    std::vector<std::string> seen_aspects;
    for (const LibraryPriorityConfig &entry : loaded.library_priority) {
      if (!known_aspect(entry.aspect)) {
        throw std::runtime_error(
            "library_priority.aspect 未知: " + entry.aspect +
            "（支持 metadata / lyrics / stream / artwork / search）");
      }
      for (const std::string &other : seen_aspects) {
        if (other == entry.aspect) {
          throw std::runtime_error("library_priority.aspect 重复: " +
                                   entry.aspect);
        }
      }
      seen_aspects.push_back(entry.aspect);

      std::vector<std::string> seen;
      seen.reserve(entry.library_ids.size());
      for (const std::string &id : entry.library_ids) {
        if (id.empty()) {
          throw std::runtime_error("library_priority 不能包含空 library_id");
        }
        for (const std::string &other : seen) {
          if (other == id) {
            throw std::runtime_error(
                "library_priority(" + entry.aspect + ") 出现重复的 library_id: " +
                id);
          }
        }
        seen.push_back(id);
      }
    }
  }

  // 工厂用的配置块在全部覆盖与校验之后生成，保证 options_json 是最终生效值。
  loaded.local.options_json = local_options_json(loaded.local);
  refresh_netease_options_json(loaded.netease);

  g_config = loaded;
  g_loaded = true;
  return g_config;
}

void setPort(int port) {
  if (port <= 0 || port > 65535) {
    throw std::runtime_error("main_port 超出范围 (1-65535): " +
                             std::to_string(port));
  }
  get();
  g_config.port = port;
}

void setJellyfinPort(int port) {
  if (port <= 0 || port > 65535) {
    throw std::runtime_error("jellyfin.port 超出范围 (1-65535): " +
                             std::to_string(port));
  }
  get();
  g_config.jellyfin_port = port;
}

void setJellyfinEnabled(bool enabled) {
  get();
  g_config.jellyfin_enabled = enabled;
}

void setNeteaseEnabled(bool enabled) {
  get();
  g_config.netease.enabled = enabled;
  refresh_netease_options_json(g_config.netease);
}

void setNeteaseApi(std::string api_base) {
  if (api_base.empty()) {
    throw std::runtime_error("netease.api_base 不能为空");
  }
  const bool http = api_base.rfind("http://", 0) == 0;
  const bool https = api_base.rfind("https://", 0) == 0;
  if (!http && !https) {
    throw std::runtime_error("netease.api_base 必须是 http(s) URL: " + api_base);
  }
  get();
  g_config.netease.api_base = std::move(api_base);
  refresh_netease_options_json(g_config.netease);
}

void setNeteaseCookie(std::string cookie) {
  get();
  g_config.netease.cookie = std::move(cookie);
  refresh_netease_options_json(g_config.netease);
}

void setNeteaseUid(std::string uid) {
  get();
  g_config.netease.uid = std::move(uid);
  refresh_netease_options_json(g_config.netease);
}

} // namespace config
