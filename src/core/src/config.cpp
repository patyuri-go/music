#include "core/config.h"

#include <json/json.h>

#include "core/json_util.h"

#include <cstdlib>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <unordered_set>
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
  json["playlist_dir"] = cfg.playlist_dir.string();
  json["metadata_ttl_ms"] = cfg.metadata_ttl_ms;
  json["storage_host"] = cfg.storage_host;
  json["storage_port"] = cfg.storage_port;
  json["storage_scheme"] = cfg.storage_scheme;
  json["storage_timeout_ms"] = cfg.storage_timeout_ms;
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

} // namespace

std::string library_options_json(const LibraryConfig &library) {
  if (library.type == "local") {
    return local_options_json(std::get<LocalLibraryConfig>(library.options));
  }
  return netease_options_json(std::get<NeteaseConfig>(library.options));
}

fs::path resolve_plugins_dir(const std::string &config_file,
                             const fs::path &plugins_dir) {
  if (plugins_dir.empty()) {
    return {};
  }
  if (plugins_dir.is_absolute()) {
    return plugins_dir.lexically_normal();
  }

  std::error_code ec;
  fs::path base = fs::current_path(ec);
  if (ec) {
    base = fs::path(".");
    ec.clear();
  }
  if (!config_file.empty()) {
    const fs::path config_path = fs::absolute(config_file, ec);
    if (!ec && fs::exists(config_path, ec) && !ec) {
      base = config_path.parent_path();
    }
    ec.clear();
  }
  const fs::path resolved = base / plugins_dir;
  if (resolved.is_absolute()) {
    return resolved.lexically_normal();
  }
  const fs::path absolute = fs::absolute(resolved, ec);
  return ec ? resolved.lexically_normal() : absolute.lexically_normal();
}

const Config &get() {
  if (!g_loaded) {
    load();
  }
  return g_config;
}

const Config &load(const std::string &file) {
  Config loaded;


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
    if (json.isMember("plugins_dir")) {
      if (!json["plugins_dir"].isString()) {
        throw std::runtime_error("plugins_dir 必须是字符串");
      }
      loaded.plugins_dir = json["plugins_dir"].asString();
    }
    if (json.isMember("strict_plugins")) {
      if (!json["strict_plugins"].isBool()) {
        throw std::runtime_error("strict_plugins 必须是布尔值");
      }
      loaded.strict_plugins = json["strict_plugins"].asBool();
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

    if (json.isMember("plugin_api_pool")) {
      const auto &pool = json["plugin_api_pool"];
      if (pool.isMember("workers")) {
        loaded.plugin_api_pool.workers =
            static_cast<int>(pool["workers"].asInt64());
      }
      if (pool.isMember("queue")) {
        loaded.plugin_api_pool.queue =
            static_cast<int>(pool["queue"].asInt64());
      }
      if (pool.isMember("timeout_ms")) {
        loaded.plugin_api_pool.timeout_ms =
            static_cast<int>(pool["timeout_ms"].asInt64());
      }
    }

    // 媒体库：libraries 是唯一权威来源，必须恰好包含一个 local 库。
    if (!json.isMember("libraries")) {
      throw std::runtime_error("配置缺少 libraries");
    }
    const auto &libs = json["libraries"];
    if (!libs.isArray()) {
      throw std::runtime_error("libraries 必须是数组");
    }
    loaded.libraries.clear();
    int local_count = 0;
    int enabled_count = 0;
    int enabled_netease_count = 0;
    for (const auto &item : libs) {
      if (!item.isObject()) {
        throw std::runtime_error("libraries 的每一项必须是对象");
      }
      const std::string type =
          item.isMember("type") ? item["type"].asString() : std::string{};
      const std::string id =
          item.isMember("id") ? item["id"].asString() : std::string{};
      const std::string display_name =
          item.isMember("display_name") ? item["display_name"].asString()
                                        : std::string{};
      if (type.empty()) {
        throw std::runtime_error("libraries 项缺少 type");
      }
      if (id.empty()) {
        throw std::runtime_error("libraries 项缺少 id");
      }
      if (display_name.empty()) {
        throw std::runtime_error("libraries 项缺少 display_name: " + id);
      }
      check_library_id(id, "libraries 项");

      LibraryConfig library;
      library.type = type;
      library.id = id;
      library.display_name = display_name;
      library.enabled =
          item.isMember("enabled") ? item["enabled"].asBool() : true;
      // 旧字段 libraries[].priority 已废弃：忽略且不报错。
      if (library.enabled) {
        ++enabled_count;
        if (type == "netease") {
          ++enabled_netease_count;
        }
      }

      if (type == "local") {
        ++local_count;
        if (local_count > 1) {
          throw std::runtime_error("libraries 只允许一个 type=local 的本地库");
        }
        LocalLibraryConfig options;
        options.id = id;
        if (item.isMember("storage_host")) {
          options.storage_host = item["storage_host"].asString();
        }
        if (item.isMember("storage_port")) {
          options.storage_port =
              static_cast<int>(item["storage_port"].asInt64());
        }
        if (item.isMember("storage_scheme")) {
          options.storage_scheme = item["storage_scheme"].asString();
        }
        if (item.isMember("storage_timeout_ms")) {
          options.storage_timeout_ms =
              static_cast<int>(item["storage_timeout_ms"].asInt64());
        }
        if (item.isMember("playlist_dir")) {
          options.playlist_dir = item["playlist_dir"].asString();
        }
        if (item.isMember("metadata_ttl_ms")) {
          options.metadata_ttl_ms =
              static_cast<int>(item["metadata_ttl_ms"].asInt64());
        }
        library.options = std::move(options);
      } else if (type == "netease") {
        NeteaseConfig options;
        options.id = id;
        options.enabled = library.enabled;
        if (item.isMember("api_base")) {
          options.api_base = item["api_base"].asString();
        }
        if (item.isMember("cookie")) {
          options.cookie = item["cookie"].asString();
        }
        if (item.isMember("default_level")) {
          options.default_level = item["default_level"].asString();
        }
        if (item.isMember("uid")) {
          const auto &uid = item["uid"];
          if (uid.isNumeric()) {
            options.uid = std::to_string(uid.asInt64());
          } else if (uid.isString()) {
            options.uid = uid.asString();
          }
        }
        if (item.isMember("timeout_ms")) {
          options.timeout_ms =
              static_cast<int>(item["timeout_ms"].asInt64());
        }
        if (item.isMember("metadata_ttl_ms")) {
          options.metadata_ttl_ms =
              static_cast<int>(item["metadata_ttl_ms"].asInt64());
        }
        if (item.isMember("max_concurrency")) {
          options.max_concurrency =
              static_cast<int>(item["max_concurrency"].asInt64());
        }
        if (item.isMember("min_request_interval_ms")) {
          options.min_request_interval_ms =
              static_cast<int>(item["min_request_interval_ms"].asInt64());
        }
        if (item.isMember("real_ip")) {
          options.real_ip = item["real_ip"].asString();
        }
        library.options = std::move(options);
      } else {
        throw std::runtime_error("libraries 存在未知 type: " + type +
                                 "（只支持 local / netease）");
      }
      loaded.libraries.push_back(std::move(library));
    }
    if (local_count != 1) {
      throw std::runtime_error("libraries 必须恰好包含一个 type=local 的库");
    }
    if (enabled_count == 0) {
      throw std::runtime_error("libraries 至少需要一个启用的库");
    }
    if (enabled_netease_count > 1) {
      throw std::runtime_error("libraries 最多只能启用一个 netease 库");
    }

    // 方面优先级：{ "metadata": { "local-main": 10, ... }, ... }
    // 数字越小越优先；旧数组格式不再兼容。
    if (json.isMember("library_priority")) {
      const auto &lp = json["library_priority"];
      if (!lp.isObject()) {
        throw std::runtime_error(
            "library_priority 必须是对象（aspect -> {library_id: number}）");
      }
      loaded.library_priority.clear();
      for (const std::string &aspect : lp.getMemberNames()) {
        if (!known_library_aspect(aspect)) {
          throw std::runtime_error("library_priority 含未知 aspect: " + aspect);
        }
        const auto &entries = lp[aspect];
        if (!entries.isObject()) {
          throw std::runtime_error("library_priority." + aspect +
                                   " 必须是对象");
        }
        auto &target = loaded.library_priority[aspect];
        for (const std::string &library_id : entries.getMemberNames()) {
          const auto &value = entries[library_id];
          std::int64_t number = 0;
          if (value.isInt64()) {
            number = value.asInt64();
          } else if (value.isUInt64()) {
            const std::uint64_t raw = value.asUInt64();
            if (raw > static_cast<std::uint64_t>(kMaxLibraryPriority)) {
              throw std::runtime_error("library_priority." + aspect + "." +
                                       library_id + " 超出范围 (0-" +
                                       std::to_string(kMaxLibraryPriority) +
                                       ")");
            }
            number = static_cast<std::int64_t>(raw);
          } else {
            throw std::runtime_error("library_priority." + aspect + "." +
                                     library_id + " 必须是整数");
          }
          if (number < 0 || number > kMaxLibraryPriority) {
            throw std::runtime_error(
                "library_priority." + aspect + "." + library_id +
                " 超出范围 (0-" + std::to_string(kMaxLibraryPriority) + ")");
          }
          target[library_id] = static_cast<std::int32_t>(number);
        }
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
  for (const auto &library : loaded.libraries) {
    if (library.type != "local") {
      continue;
    }
    const auto &local = std::get<LocalLibraryConfig>(library.options);
    const std::string what = "本地库(" + library.id + ")";
    check_library_id(local.id, what);
    if (local.metadata_ttl_ms < 0) {
      throw std::runtime_error(what + " metadata_ttl_ms 不能为负数");
    }
    if (local.storage_host.empty() ||
        local.storage_host.find('/') != std::string::npos ||
        local.storage_host.find(':') != std::string::npos) {
      throw std::runtime_error(
          what + " storage_host 必须是裸主机名/IP（不带 scheme、端口、路径）: " +
          local.storage_host);
    }
    if (local.storage_port <= 0 || local.storage_port > 65535) {
      throw std::runtime_error(what + " storage_port 超出范围 (1-65535): " +
                               std::to_string(local.storage_port));
    }
    if (local.storage_scheme != "http" && local.storage_scheme != "https") {
      throw std::runtime_error(what + " storage_scheme 只能是 http 或 https: " +
                               local.storage_scheme);
    }
    if (local.storage_timeout_ms <= 0) {
      throw std::runtime_error(what + " storage_timeout_ms 必须为正数: " +
                               std::to_string(local.storage_timeout_ms));
    }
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
  if (loaded.plugin_api_pool.workers < 1 ||
      loaded.plugin_api_pool.workers > 64) {
    throw std::runtime_error(
        "plugin_api_pool.workers 超出范围 (1-64): " +
        std::to_string(loaded.plugin_api_pool.workers));
  }
  if (loaded.plugin_api_pool.queue < 1 ||
      loaded.plugin_api_pool.queue > 10000) {
    throw std::runtime_error(
        "plugin_api_pool.queue 超出范围 (1-10000): " +
        std::to_string(loaded.plugin_api_pool.queue));
  }
  if (loaded.plugin_api_pool.timeout_ms < 0 ||
      loaded.plugin_api_pool.timeout_ms > 600000) {
    throw std::runtime_error(
        "plugin_api_pool.timeout_ms 超出范围 (0-600000): " +
        std::to_string(loaded.plugin_api_pool.timeout_ms));
  }
  for (const auto &library : loaded.libraries) {
    if (library.type != "netease") {
      continue;
    }
    const auto &netease = std::get<NeteaseConfig>(library.options);
    const std::string what = "网易云库(" + library.id + ")";
    if (netease.enabled && library.id != kNeteaseLibraryId) {
      throw std::runtime_error(what + " 启用时 id 必须是 " + kNeteaseLibraryId);
    }
    if (netease.timeout_ms <= 0) {
      throw std::runtime_error(what + " timeout_ms 必须为正数: " +
                               std::to_string(netease.timeout_ms));
    }
    if (netease.metadata_ttl_ms < 0) {
      throw std::runtime_error(what + " metadata_ttl_ms 不能为负数");
    }
    if (netease.max_concurrency < 1 || netease.max_concurrency > 64) {
      throw std::runtime_error(what + " max_concurrency 超出范围 (1-64): " +
                               std::to_string(netease.max_concurrency));
    }
    if (netease.min_request_interval_ms < 0) {
      throw std::runtime_error(what + " min_request_interval_ms 不能为负数");
    }
    if (netease.min_request_interval_ms > 60000) {
      throw std::runtime_error(
          what + " min_request_interval_ms 超出范围 (0-60000): " +
          std::to_string(netease.min_request_interval_ms));
    }
    if (netease.enabled && netease.api_base.empty()) {
      throw std::runtime_error(what + " api_base 不能为空");
    }
    if (netease.enabled) {
      const std::string &base = netease.api_base;
      const bool http = base.rfind("http://", 0) == 0;
      const bool https = base.rfind("https://", 0) == 0;
      if (!http && !https) {
        throw std::runtime_error(what + " api_base 必须是 http(s) URL: " + base);
      }
    }
  }

  // 优先级：aspect 必须是已知值；library_ids 必须引用已配置的库，
  // 允许引用 disabled 的库。
  {
    std::unordered_set<std::string> library_ids;
    for (const auto &library : loaded.libraries) {
      library_ids.insert(library.id);
    }
    for (const auto &entry : loaded.library_priority) {
      if (!known_library_aspect(entry.first)) {
        throw std::runtime_error("library_priority 含未知 aspect: " +
                                 entry.first);
      }
      for (const auto &number : entry.second) {
        if (library_ids.count(number.first) == 0) {
          throw std::runtime_error(
              "library_priority(" + entry.first +
              ") 引用了不存在的库: " + number.first);
        }
      }
    }
  }

  // 工厂用的配置块在全部覆盖与校验之后生成，保证 options_json 是最终生效值。
  for (auto &library : loaded.libraries) {
    if (library.type == "local") {
      auto &options = std::get<LocalLibraryConfig>(library.options);
      options.id = library.id;
      options.options_json = library_options_json(library);
    } else {
      auto &options = std::get<NeteaseConfig>(library.options);
      options.id = library.id;
      options.enabled = library.enabled;
      options.options_json = library_options_json(library);
    }
  }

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

} // namespace config
