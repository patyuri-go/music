#include "core/config.h"
#include "core/config_file.h"
#include "core/config_store.h"
#include <json/json.h>

#include "core/json_util.h"

#include "db/database.h"
#include "db/db.h"
#include "http/server.h"
#include "http/util.h"
#include "api/jellyfin/jellyfin.h"
#include "api/subsonic/subsonic.h"
#include "core/error.h"
#include "media/lyrics_ttml.h"
#include "runtime/media_runtime.h"
#include "storage/http_storage_reader.h"
#include "net/http_stream.h"
#include "streaming/stream_http.h"
#include "streaming/stream_scheduler.h"
#include "api/v1/v1.h"
#include "providers/netease/api/ids.h"
#include "media/metadata.h"
#include "db/schema.h"
#include "plugin/crypto/crypto_module.h"
#include "plugin/http/http_module.h"
#include "plugin/media/media_library_module.h"
#include "plugin/plugin_host.h"
#include "plugin/settings/settings_module.h"


#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <system_error>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <utility>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;

using http_util::jsonResponse;
using http_util::urlDecode;

namespace {

const db::Cell &cellAt(const db::Row &row, std::size_t index) {
  static const db::Cell kNull{db::Null{}};
  return index < row.size() ? row[index] : kNull;
}

std::int64_t intAt(const db::Row &row, std::size_t index) {
  const db::Cell &cell = cellAt(row, index);
  if (const auto *value = std::get_if<std::int64_t>(&cell.value)) {
    return *value;
  }
  if (const auto *value = std::get_if<double>(&cell.value)) {
    return static_cast<std::int64_t>(*value);
  }
  if (const auto *value = std::get_if<std::string>(&cell.value)) {
    try {
      return std::stoll(*value);
    } catch (...) {
      return 0;
    }
  }
  return 0;
}

std::string textAt(const db::Row &row, std::size_t index) {
  const db::Cell &cell = cellAt(row, index);
  if (const auto *value = std::get_if<std::string>(&cell.value)) {
    return *value;
  }
  if (const auto *value = std::get_if<std::int64_t>(&cell.value)) {
    return std::to_string(*value);
  }
  if (const auto *value = std::get_if<double>(&cell.value)) {
    return std::to_string(*value);
  }
  return {};
}

void bootstrap(const std::string &config_file) {
  const auto &cfg = config::load(config_file);

  // 主库后端在启动时一次性确定：本地 SQLite 或远端 PostgreSQL。
  db::init(cfg.database);
  db::Session &session = db::mainSession();
  session.query("SELECT 1");

  // 主库只支持 PostgreSQL，不再有 SQLite 回退分支。
  // PostgreSQL 不做 schema 迁移，只建空库并校验版本。
  schema::ensurePostgresSchema(session);
  std::cout << "[boot] db=postgres://" << cfg.database.postgres.url
            << " static_dir=" << cfg.static_dir
            << " page_size=" << cfg.page_size << std::endl;
  std::cout << "[boot] schema 版本 " << schema::kVersion << "，就绪"
            << std::endl;

}

// 静态资源路径限定在 static_dir 内（/web/<path>）。
std::optional<fs::path> resolveWithin(const fs::path &root,
                                      const std::string &relative) {
  std::error_code ec;
  const fs::path base = fs::weakly_canonical(root, ec);
  if (ec) {
    return std::nullopt;
  }
  const fs::path target = fs::weakly_canonical(root / relative, ec);
  if (ec) {
    return std::nullopt;
  }
  const fs::path rel = target.lexically_relative(base);
  if (rel.empty()) {
    return std::nullopt;
  }
  for (const auto &part : rel) {
    if (part == "..") {
      return std::nullopt;
    }
  }
  return target;
}

std::optional<media_library::SourceRef>
api_ref(const std::string &text, media_library::EntityType type) {
  const std::optional<media_library::SourceRef> ref =
      media_library::parse_ref(text);
  if (!ref.has_value() || ref->entity_type != type) {
    return std::nullopt;
  }
  return ref;
}

std::string ref_text(const media_library::SourceRef &ref) {
  return media_library::to_string(ref);
}

// 详情页要完整子项：按游标翻页直到取完（与 Subsonic 门面同一策略）。
template <typename T, typename Fetch> std::vector<T> fetch_all(Fetch fetch) {
  std::vector<T> out;
  std::optional<std::string> cursor;
  for (int guard = 0; guard < 1000; ++guard) {
    media_library::PageRequest page;
    page.limit = 1000000;
    page.cursor = cursor;
    auto result = fetch(page);
    if (!result.ok()) {
      break;
    }
    media_library::Page<T> value = std::move(result).value().value;
    for (T &item : value.items) {
      out.push_back(std::move(item));
    }
    if (!value.next_cursor.has_value()) {
      break;
    }
    cursor = std::move(value.next_cursor);
  }
  return out;
}

Json::Value strings_json(const std::vector<std::string> &values) {
  Json::Value list(Json::arrayValue);
    for (const std::string &value : values) {
    list.append(value);
  }
  return std::move(list);
}

Json::Value
artist_links_json(const std::vector<media_library::ArtistLink> &links) {
  Json::Value list(Json::arrayValue);
  for (const media_library::ArtistLink &link : links) {
    Json::Value item;
    item["id"] = ref_text(link.ref);
    item["name"] = link.name;
    list.append(std::move(item));
  }
  return std::move(list);
}

Json::Value album_artist_links_json(
    const std::vector<media_library::AlbumArtistLink> &links) {
  Json::Value list(Json::arrayValue);
  for (const media_library::AlbumArtistLink &link : links) {
    Json::Value item;
    item["id"] = ref_text(link.ref);
    item["name"] = link.name;
    list.append(std::move(item));
  }
  return std::move(list);
}

std::string artistKeyOf(const std::vector<std::string> &names) {
  std::vector<std::string> sorted;
  for (const auto &n : names) {
    std::string lowered;
    for (const char c : n) {
      lowered.push_back(
          static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    if (!lowered.empty()) {
      sorted.push_back(lowered);
    }
  }
  std::sort(sorted.begin(), sorted.end());
  sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
  std::string key;
  for (std::size_t i = 0; i < sorted.size(); ++i) {
    if (i != 0) {
      key += '|';
    }
    key += sorted[i];
  }
  return key;
}

int ensureArtistId(db::Session &db, const std::string &name) {
  if (name.empty()) {
    return 0;
  }
  db.execute(schema::sql::artistInsert(db.dialect()), {name});
  const auto result = db.query(schema::sql::kArtistByName, {name});
  return result.rows.empty() ? 0 : static_cast<int>(intAt(result.rows.front(), 0));
}

std::vector<int> ensureArtistIds(db::Session &db,
                                 const std::vector<std::string> &names) {
  std::vector<int> ids;
  for (const auto &n : names) {
    const int id = ensureArtistId(db, n);
    if (id != 0) {
      ids.push_back(id);
    }
  }
  return ids;
}

int ensureAlbumId(db::Session &db, const std::string &name,
                  const std::string &key) {
  db.execute(schema::sql::albumUpsert(db.dialect()), {name, key});
  const auto result = db.query(schema::sql::kAlbumByKey, {name, key});
  return result.rows.empty() ? 0 : static_cast<int>(intAt(result.rows.front(), 0));
}

void setTrackArtists(db::Session &db, int track_id,
                     const std::vector<int> &artist_ids) {
  db.execute(schema::sql::kTrackArtistClear,
             {static_cast<std::int64_t>(track_id)});
  std::int64_t position = 0;
  for (const int aid : artist_ids) {
    db.execute(schema::sql::trackArtistInsert(db.dialect()),
               {static_cast<std::int64_t>(track_id),
                static_cast<std::int64_t>(aid), position++});
  }
}

void setAlbumArtists(db::Session &db, int album_id,
                     const std::vector<int> &artist_ids) {
  db.execute(schema::sql::kAlbumArtistClear,
             {static_cast<std::int64_t>(album_id)});
  std::int64_t position = 0;
  for (const int aid : artist_ids) {
    db.execute(schema::sql::albumArtistInsert(db.dialect()),
               {static_cast<std::int64_t>(album_id),
                static_cast<std::int64_t>(aid), position++});
  }
}

std::string joinArtistNames(const std::vector<media_library::ArtistLink> &v) {
  std::string out;
  for (const auto &artist : v) {
    if (!out.empty()) {
      out += "; ";
    }
    out += artist.name;
  }
  return out;
}

std::string joinAlbumArtistNames(
    const std::vector<media_library::AlbumArtistLink> &v) {
  std::string out;
  for (const auto &artist : v) {
    if (!out.empty()) {
      out += "; ";
    }
    out += artist.name;
  }
  return out;
}

Json::Value playlistSummaryJson(const media_library::PlaylistSummary &p) {
  Json::Value w;
  w["id"] = p.ref.entity_id;
  w["name"] = p.name;
  w["song_count"] = static_cast<Json::Int64>(p.song_count);
  w["total_duration_ms"] = static_cast<Json::Int64>(p.total_duration_ms);
  return w;
}

std::string local_library_id() {
  for (const auto &library : config::get().libraries) {
    if (library.type == "local") {
      return library.id;
    }
  }
  return {};
}

std::string playlistTrackPath(const media_library::TrackRef &ref) {
  // 全局歌单只存引用；原生 API 的 path 字段按本地库曲目 id 回查一次。
  if (ref.library_id != local_library_id() ||
      ref.entity_type != media_library::EntityType::Track) {
    return {};
  }
  std::int64_t id = 0;
  try {
    id = std::stoll(ref.entity_id);
  } catch (...) {
    return {};
  }
  const auto rows =
      db::mainSession().query("SELECT path FROM track WHERE id = ?", {id});
  if (rows.rows.empty()) {
    return {};
  }
  return textAt(rows.rows.front(), 0);
}

Json::Value playlistDetailJson(const media_library::Playlist &p) {
  media_library::PlaylistSummary summary;
  summary.ref = p.ref;
  summary.name = p.name;
  summary.description = p.description;
  summary.song_count = static_cast<int>(p.tracks.size());
  for (const media_library::Track &track : p.tracks) {
    summary.total_duration_ms += track.duration_ms.value_or(0);
  }
  Json::Value w = playlistSummaryJson(summary);
  Json::Value songs(Json::arrayValue);
  for (const media_library::Track &track : p.tracks) {
    Json::Value sw;
    sw["path"] = playlistTrackPath(track.ref);
    sw["album"] = track.album.has_value() ? track.album->title : "";
    sw["album_artist"] = joinAlbumArtistNames(track.album_artists);
    sw["matched"] = !track.ref.entity_id.empty();
    long long track_id = 0;
    try {
      track_id = std::stoll(track.ref.entity_id);
    } catch (...) {
      track_id = 0;
    }
    sw["track_id"] = static_cast<Json::Int64>(track_id);
    sw["title"] = track.title;
    sw["artist"] = joinArtistNames(track.artists);
    songs.append(std::move(sw));
  }
  w["songs"] = songs;
  return w;
}

// ---------------------------------------------------------------------------
// 路由声明 → Drogon 注册
//
// 保留原文件里 `MUSICD_ROUTE(app, path)(lambda)` / `.methods(...)` 的写法，
// 内部把 `<string>`/`<int>`/`<path>` 翻译成 Drogon 占位符：
//   <string>、<int> → {n}（不跨斜杠）
//   <path>          → (.*)（跨斜杠，走正则路由）
// ---------------------------------------------------------------------------

struct RouteSpec {
  std::string pattern;
  bool regex = false;
};

RouteSpec makeRouteSpec(const std::string &raw) {
  RouteSpec spec;
  spec.regex = raw.find("<path>") != std::string::npos;
  int index = 0;
  for (std::size_t i = 0; i < raw.size();) {
    if (raw[i] == '<') {
      const std::size_t close = raw.find('>', i);
      if (close == std::string::npos) {
        spec.pattern.append(raw.substr(i));
        break;
      }
      const std::string name = raw.substr(i + 1, close - i - 1);
      if (spec.regex) {
        spec.pattern += (name == "path") ? "(.*)" : "([^/]*)";
      } else {
        ++index;
        spec.pattern.push_back('{');
        spec.pattern += std::to_string(index);
        spec.pattern.push_back('}');
      }
      i = close + 1;
      continue;
    }
    spec.pattern.push_back(raw[i]);
    ++i;
  }
  return spec;
}

struct RouteBuilder {
  int port;
  RouteSpec spec;
  std::vector<drogon::HttpMethod> verbs{drogon::Get};
  bool blocking_route = false;
  bool inline_route = false;

  RouteBuilder(int p, std::string raw)
      : port(p), spec(makeRouteSpec(raw)) {}

  template <typename... M> RouteBuilder &methods(M... m) {
    verbs = {m...};
    return *this;
  }

  // 会等待上游/数据库的 handler 走独立池，不占 Drogon IO 线程。
  // 现在 onPort* 默认就投池，这个标记只为可读性保留。
  RouteBuilder &blocking() {
    blocking_route = true;
    return *this;
  }

  // 零成本路由（静态资源、健康检查、预检）：留在 Drogon IO 线程内联执行。
  RouteBuilder &inlineIo() {
    inline_route = true;
    return *this;
  }

  template <typename F> void operator()(F f) const {
    for (const drogon::HttpMethod method : verbs) {
      if (spec.regex) {
        if (inline_route) {
          http_server::onPortInlineRegex(port, method, spec.pattern, f);
        } else if (blocking_route) {
          http_server::onPortBlockingRegex(port, method, spec.pattern, f);
        } else {
          http_server::onPortRegex(port, method, spec.pattern, f);
        }
      } else {
        if (inline_route) {
          http_server::onPortInline(port, method, spec.pattern, f);
        } else if (blocking_route) {
          http_server::onPortBlocking(port, method, spec.pattern, f);
        } else {
          http_server::onPort(port, method, spec.pattern, f);
        }
      }
    }
  }

  // 异步 handler：void(req, callback, args...)。用于需要等存储服务的路由。
  template <typename F> void async(F f) const {
    for (const drogon::HttpMethod method : verbs) {
      if (spec.regex) {
        http_server::onPortRegexAsync(port, method, spec.pattern, f);
      } else {
        http_server::onPortAsync(port, method, spec.pattern, f);
      }
    }
  }
};

} // namespace

#define MUSICD_ROUTE(app, url) RouteBuilder((cfg.port), (url))

int main(int argc, char *argv[]) {
  // --config 必须在加载配置之前解析；其余参数都是加载后的覆盖项。
  std::string config_file = "config.json";
  try {
    for (int i = 1; i < argc; ++i) {
      if (std::string(argv[i]) == "--config") {
        if (i + 1 >= argc) {
          throw std::runtime_error("--config 缺少参数值");
        }
        config_file = argv[++i];
      }
    }
    bootstrap(config_file);
  } catch (const std::exception &e) {
    std::cerr << "[fatal] 启动失败: " << e.what() << std::endl;
    return 1;
  }

  try {
    for (int i = 1; i < argc; ++i) {
      const std::string arg = argv[i];
      auto next = [&](const char *name) -> std::string {
        if (i + 1 >= argc) {
          throw std::runtime_error(std::string(name) + " 缺少参数值");
        }
        return argv[++i];
      };
      if (arg == "--config") {
        next("--config");  // 已在 bootstrap 前读取。
      } else if (arg == "--port") {
        config::setPort(std::stoi(next("--port")));
      } else if (arg == "--jellyfin-port") {
        config::setJellyfinPort(std::stoi(next("--jellyfin-port")));
      } else if (arg == "--jellyfin-enabled") {
        const std::string v = next("--jellyfin-enabled");
        config::setJellyfinEnabled(v == "1" || v == "true" || v == "TRUE");
      } else if (arg == "--help" || arg == "-h") {
        std::cout << "用法: musicd [选项]\n"
                  << "  --config PATH          配置文件 (默认 config.json)\n"
                  << "  --port N               主服务端口 (默认 5667)\n"
                  << "  --jellyfin-port N      Jellyfin 端口 (默认 9000)\n"
                  << "  --jellyfin-enabled B   是否启用 Jellyfin (1/0)\n"
                  << "  -h, --help             显示帮助\n";
        return 0;
      } else {
        std::cerr << "[fatal] 未知参数: " << arg << "（用 --help 查看用法）"
                  << std::endl;
        return 1;
      }
    }
  } catch (const std::exception &e) {
    std::cerr << "[fatal] 参数错误: " << e.what() << std::endl;
    return 1;
  }

  const auto &cfg = config::get();

  // 数字优先级表的唯一实例：配置观察器写配置层，插件模块写插件层，
  // MediaRuntime 与 Router/EntityLinkResolver 读取。
  auto priority_table = std::make_shared<media_library::LibraryPriorityTable>();
  priority_table->replace_config(cfg.library_priority);

  config::ConfigStore config_store;
  try {
    auto persister =
        std::make_shared<config::FileConfigPersister>(config_file);
    config_store = config::make_config_store(
        cfg, std::move(persister),
        [priority_table](const config::Config &next) {
          priority_table->replace_config(next.library_priority);
        });
  } catch (const std::exception &e) {
    std::cerr << "[fatal] 配置存储初始化失败: " << e.what() << std::endl;
    return 1;
  }
  const config::LibrariesConfig libraries = config_store.libraries->libraries();

  const config::LibraryConfig *local_library = nullptr;
  for (const auto &library : libraries) {
    if (library.type == "local") {
      local_library = &library;
      break;
    }
  }
  if (local_library == nullptr) {
    std::cerr << "[fatal] 配置缺少 local 媒体库" << std::endl;
    return 1;
  }
  const auto &local_options =
      std::get<config::LocalLibraryConfig>(local_library->options);

  // 字节出口的运行时参数：音频/封面两个阻塞池 + 超时 + 上游水位。
  // 池必须在 app().run() 之前启动，否则入站请求找不到 worker。
  stream_http::configure({cfg.http_stream.send_timeout_ms,
                          cfg.http_stream.setup_timeout_ms});
  musicd::io::set_upstream_buffer_bytes(
      static_cast<std::size_t>(cfg.http_stream.upstream_buffer_bytes));
  {
    stream_http::SchedulerOptions options;
    options.audio_workers = cfg.http_stream.audio_workers;
    options.audio_queue = cfg.http_stream.audio_queue;
    options.image_workers = cfg.http_stream.image_workers;
    options.image_queue = cfg.http_stream.image_queue;
    stream_http::Scheduler::instance().start(options);
    std::cout << "[boot] stream audio=" << options.audio_workers << "/"
              << options.audio_queue << " image=" << options.image_workers
              << "/" << options.image_queue << std::endl;
  }

  // 元数据 API 的独立阻塞池：与音视频/封面池隔离，慢查询不挤占字节流。
  http_server::startRequestPool(cfg.http_api_pool.request_workers,
                                cfg.http_api_pool.request_queue,
                                cfg.http_api_pool.request_timeout_ms);
  std::cout << "[boot] http_api_pool workers="
            << cfg.http_api_pool.request_workers
            << " queue=" << cfg.http_api_pool.request_queue
            << " timeout_ms=" << cfg.http_api_pool.request_timeout_ms
            << std::endl;

  // 本地库的字节来源：外部存储服务。其余库（网易云等）不走这条链路。
  storage::Options storage_options;
  storage_options.host = local_options.storage_host;
  storage_options.port = local_options.storage_port;
  storage_options.scheme = local_options.storage_scheme;
  storage_options.timeout_ms = local_options.storage_timeout_ms;
  auto storage_reader =
      std::make_shared<storage::HttpStorageReader>(storage_options);
  std::cout << "[boot] storage=" << storage_options.scheme << "://"
            << storage_options.host << ":" << storage_options.port
            << " timeout_ms=" << storage_options.timeout_ms << std::endl;

  // 图片缓存的配置在这里汇总；实际 CacheLibrary 由 MediaRuntime 创建并
  // 注入 LocalLibrary / NeteaseLibrary。
  media_library::CacheLibraryOptions cache_options;
  cache_options.enabled = cfg.image_cache.enabled;
  cache_options.directory = cfg.image_cache.dir;
  cache_options.max_bytes = cfg.image_cache.max_bytes;
  cache_options.revalidate_interval_ms =
      cfg.image_cache.revalidate_interval_ms;
  cache_options.revalidate_workers = cfg.image_cache.revalidate_workers;
  cache_options.revalidate_queue_capacity =
      static_cast<std::size_t>(cfg.image_cache.revalidate_queue_capacity);
  cache_options.gc_interval_seconds = cfg.image_cache.gc_interval_seconds;

  auto built = media_library::build_media_runtime_options(
      libraries, cache_options);
  if (!built.ok()) {
    std::cerr << "[fatal] 媒体库配置无效: " << built.error().message
              << std::endl;
    return 1;
  }
  media_library::MediaRuntimeOptions runtime_options =
      std::move(built).value();
  runtime_options.netease_config = config_store.netease;
  runtime_options.storage = std::move(storage_reader);
  runtime_options.priorities = priority_table;

  std::unique_ptr<media_library::MediaRuntime> media_runtime;
  try {
    media_runtime =
        std::make_unique<media_library::MediaRuntime>(runtime_options);
  } catch (const std::exception &e) {
    std::cerr << "[fatal] 媒体库路由初始化失败: " << e.what() << std::endl;
    return 1;
  }

  // 插件在入站请求开始前同步加载。默认单个插件失败只记录；strict_plugins
  // 为 true 时任何失败都终止启动。插件目录为空表示禁用插件。
  std::unique_ptr<musicd::plugin::PluginHost> plugin_host;
  if (cfg.plugins_dir.empty()) {
    std::cout << "[boot] 插件已禁用 (plugins_dir=\"\")\n";
  } else {
    const fs::path plugins_dir =
        config::resolve_plugins_dir(config_file, cfg.plugins_dir);
    std::error_code plugin_ec;
    const bool missing = !fs::exists(plugins_dir, plugin_ec) && !plugin_ec;
    if (missing) {
      std::cout << "[boot] 插件目录不存在: " << plugins_dir.string()
                << " plugins=0\n";
    } else {
      try {
        auto registry = media_library::library_registry_ptr();
        if (!registry) {
          std::cerr << "[fatal] 媒体库注册表不可用" << std::endl;
          return 1;
        }
        musicd::plugin::PluginHostOptions plugin_options;
        plugin_options.plugins_dir = plugins_dir;
        plugin_options.strict = cfg.strict_plugins;
        plugin_options.fail_if_all_failed = false;
        std::vector<std::string> reserved_library_ids;
        reserved_library_ids.reserve(libraries.size());
        for (const config::LibraryConfig &library : libraries) {
          reserved_library_ids.push_back(library.id);
        }
        plugin_options.modules.push_back(
            std::make_shared<musicd::plugin::MediaLibraryModule>(
                std::move(registry), priority_table,
                std::move(reserved_library_ids),
                media_library::cache_library_ptr()));
        plugin_options.modules.push_back(
            std::make_shared<musicd::plugin::HttpModule>());
        plugin_options.modules.push_back(
            std::make_shared<musicd::plugin::SettingsModule>());
        plugin_options.modules.push_back(
            std::make_shared<musicd::plugin::CryptoModule>());
        plugin_host = std::make_unique<musicd::plugin::PluginHost>(
            std::move(plugin_options));

        auto loaded = plugin_host->load_all();
        if (!loaded.ok()) {
          std::cerr << "[fatal] 插件加载失败: " << loaded.error().message
                    << std::endl;
          plugin_host.reset();
          return 1;
        }
        for (const auto &error : loaded.value().errors) {
          std::cerr << "[plugin] " << error << std::endl;
        }
        std::cout << "[boot] plugins dir=" << plugins_dir.string() << "\n";
        std::cout << "[boot] plugins loaded=" << loaded.value().plugins.size()
                  << "\n";
      } catch (const std::exception &e) {
        std::cerr << "[fatal] 插件系统初始化失败: " << e.what() << std::endl;
        plugin_host.reset();
        return 1;
      }
    }
  }

  MUSICD_ROUTE(app, "/").inlineIo()([&cfg](const http_server::RequestPtr &req) {
    return drogon::HttpResponse::newFileResponse(
        (cfg.static_dir / "index.html").string(), 0, 0, false, "",
        drogon::CT_NONE, "", req);
  });

  MUSICD_ROUTE(app, "/web/<path>").inlineIo()([&cfg](const http_server::RequestPtr &req,
                                        std::string path) {
    auto target = resolveWithin(cfg.static_dir, path);
    if (!target) {
      return http_server::textResponse(403, "forbidden");
    }
    // 目录（典型是 `/web/` 解析到 web 根）不能被 newFileResponse 处理，
    // 它返回 500；原先这里走 404，保持一致。
    std::error_code ec;
    if (!std::filesystem::is_regular_file(*target, ec)) {
      return jsonResponse(404, "{\"erro\":true}");
    }
    return drogon::HttpResponse::newFileResponse(target->string(), 0, 0, false,
                                                 "", drogon::CT_NONE, "", req);
  });

  // ---- 原生统一读门面 /api/v1：直接依赖 MediaRouter + LibraryDirectory ----
  // 这一层只做参数解析与 JSON 序列化，不选源、不组合、不拼字段。
  MUSICD_ROUTE(app, "/api/v1/libraries")([](const http_server::RequestPtr &req) {
    return api_v1::libraries(req);
  });
  MUSICD_ROUTE(app, "/api/v1/providers").inlineIo()([](const http_server::RequestPtr &req) {
    return api_v1::provider_health(req);
  });
  MUSICD_ROUTE(app, "/api/v1/health/providers").inlineIo()([](const http_server::RequestPtr &req) {
    return api_v1::provider_health(req);
  });
  MUSICD_ROUTE(app, "/api/v1/search").blocking()(
      [](const http_server::RequestPtr &req) { return api_v1::search(req); });
  MUSICD_ROUTE(app, "/api/v1/tracks/<string>").blocking()(
      [](const http_server::RequestPtr &req, std::string ref) {
        return api_v1::track(req, ref);
      });
  MUSICD_ROUTE(app, "/api/v1/tracks/<string>/stream")
      .methods(drogon::Get, drogon::Head)
      .async([](const http_server::RequestPtr &req,
                std::function<void(const http_server::ResponsePtr &)> callback,
                std::string ref) {
        api_v1::track_stream(req, ref, std::move(callback));
      });
  MUSICD_ROUTE(app, "/api/v1/tracks/<string>/lyrics").blocking()(
      [](const http_server::RequestPtr &req, std::string ref) {
        return api_v1::track_lyrics(req, ref);
      });
  MUSICD_ROUTE(app, "/api/v1/tracks/<string>/artwork")
      .methods(drogon::Get, drogon::Head)
      .async([](const http_server::RequestPtr &req,
                std::function<void(const http_server::ResponsePtr &)> callback,
                std::string ref) {
        api_v1::track_artwork(req, ref, std::move(callback));
      });
  MUSICD_ROUTE(app, "/api/v1/albums/<string>").blocking()(
      [](const http_server::RequestPtr &req, std::string ref) {
        return api_v1::album(req, ref);
      });
  MUSICD_ROUTE(app, "/api/v1/albums/<string>/tracks").blocking()(
      [](const http_server::RequestPtr &req, std::string ref) {
        return api_v1::album_tracks(req, ref);
      });
  MUSICD_ROUTE(app, "/api/v1/artists/<string>").blocking()(
      [](const http_server::RequestPtr &req, std::string ref) {
        return api_v1::artist(req, ref);
      });
  MUSICD_ROUTE(app, "/api/v1/artists/<string>/albums").blocking()(
      [](const http_server::RequestPtr &req, std::string ref) {
        return api_v1::artist_albums(req, ref);
      });
  MUSICD_ROUTE(app, "/api/v1/playlists").blocking()(
      [](const http_server::RequestPtr &req) { return api_v1::playlists(req); });
  MUSICD_ROUTE(app, "/api/v1/playlists/<string>").blocking()(
      [](const http_server::RequestPtr &req, std::string ref) {
        return api_v1::playlist(req, ref);
      });
  MUSICD_ROUTE(app, "/api/v1/playlists/<string>/artwork")
      .methods(drogon::Get, drogon::Head)
      .async([](const http_server::RequestPtr &req,
                std::function<void(const http_server::ResponsePtr &)> callback,
                std::string ref) {
        api_v1::playlist_artwork(req, ref, std::move(callback));
      });

  // ---- 实体链接：读写都以 SourceRef 为句柄，内部 link_id 不出进程 ----
  MUSICD_ROUTE(app, "/api/v1/entity-links")
      .methods(drogon::Post)([](const http_server::RequestPtr &req) {
        return api_v1::entity_link_create(req);
      });
  MUSICD_ROUTE(app, "/api/v1/entity-links/<string>")([](const http_server::RequestPtr &req,
                                                      std::string ref) {
    return api_v1::entity_link(req, ref);
  });
  MUSICD_ROUTE(app, "/api/v1/entity-links/<string>")
      .methods(drogon::Delete)([](const http_server::RequestPtr &req,
                                   std::string ref) {
        return api_v1::entity_link_delete(req, ref);
      });
  MUSICD_ROUTE(app, "/api/v1/entity-links/<string>/order")
      ([](const http_server::RequestPtr &req, std::string ref) {
        return api_v1::entity_link_order(req, ref);
      });
  MUSICD_ROUTE(app, "/api/v1/entity-links/<string>/members/<string>")
      .methods(drogon::Delete)([](const http_server::RequestPtr &req, std::string anchor,
                                   std::string member) {
        return api_v1::entity_link_remove_member(req, anchor, member);
      });
  MUSICD_ROUTE(app, "/api/v1/entity-links/<string>/overrides")
      .methods(drogon::Put)([](const http_server::RequestPtr &req, std::string ref) {
        return api_v1::entity_link_set_overrides(req, ref);
      });
  MUSICD_ROUTE(app, "/api/v1/entity-links/<string>/overrides/<string>")
      .methods(drogon::Delete)([](const http_server::RequestPtr &req, std::string ref,
                                   std::string aspect) {
        return api_v1::entity_link_clear_override(req, ref, aspect);
      });

  // 读接口：id 是 SourceRef 规范串；详情一律经 MediaRouter 取领域模型。
  MUSICD_ROUTE(app, "/api/track/<string>")([](std::string id_text) {
    const std::optional<media_library::SourceRef> ref =
        api_ref(id_text, media_library::EntityType::Track);
    if (!ref.has_value()) {
      return jsonResponse(404, "{\"erro\":true}");
    }
    const auto track = media_library::media_router().resolve_track(*ref, {});
    if (!track.ok()) {
      return jsonResponse(404, "{\"erro\":true}");
    }
    const media_library::Track &value = track.value().value;
    Json::Value out;
    out["id"] = ref_text(value.ref);
    out["title"] = value.title;
    out["artists"] = artist_links_json(value.artists);
    out["album_artists"] = album_artist_links_json(value.album_artists);
    out["album_id"] = value.album.has_value() ? ref_text(value.album->ref)
                                              : std::string();
    out["album_name"] = value.album.has_value() ? value.album->title
                                               : std::string();
    out["track_no"] = value.track_no.value_or(0);
    out["disc_no"] = value.disc_no.value_or(0);
    out["year"] = value.year.value_or(0);
    out["genre"] = value.genres.empty() ? std::string() : value.genres.front();
    out["genres"] = strings_json(value.genres);
    out["rating"] = value.user_data.rating;
    out["play_count"] = value.user_data.play_count;
    out["added_at"] = value.user_data.added_at;
    out["last_played"] = value.user_data.last_played;
    out["duration_ms"] = value.duration_ms.value_or(std::int64_t{0});
    out["format"] = value.audio.format;
    out["size_bytes"] = value.audio.size_bytes.value_or(std::int64_t{0});
    out["bitrate"] = value.audio.bitrate_kbps.value_or(0);
    out["sample_rate"] = value.audio.sample_rate.value_or(0);
    out["channels"] = value.audio.channels.value_or(0);
    out["has_lyrics"] = value.lyrics_available;
    out["playable"] = value.playable;
    out["artwork"] = value.artwork.has_value() ? ref_text(value.ref)
                                               : std::string();
    return jsonResponse(200, json_util::dump(out));
  });

  MUSICD_ROUTE(app, "/api/track/<int>").methods(drogon::Delete)([](int id) {
    repo::TrackRepo repo(db::mainSession());
    if (repo.remove(id)) {
      return jsonResponse(200, "{\"status\":\"ok\"}");
    }
    return jsonResponse(404, "{\"erro\":true}");
  });

  MUSICD_ROUTE(app, "/api/album/<string>")([](std::string id_text) {
    const std::optional<media_library::SourceRef> ref =
        api_ref(id_text, media_library::EntityType::Album);
    if (!ref.has_value()) {
      return jsonResponse(404, "{\"erro\":true}");
    }
    const auto album = media_library::media_router().get_album(*ref, {});
    if (!album.ok()) {
      return jsonResponse(404, "{\"erro\":true}");
    }
    const media_library::Album &value = album.value().value;
    const std::vector<media_library::Track> tracks =
        fetch_all<media_library::Track>(
            [ref](const media_library::PageRequest &page) {
              return media_library::media_router().list_album_tracks(*ref, page,
                                                                     {});
            });

    Json::Value out;
    out["id"] = ref_text(value.ref);
    out["name"] = value.title;
    out["album_artists"] = album_artist_links_json(value.artists);
    out["year"] = value.year.value_or(0);
    out["genres"] = strings_json(value.genres);
    out["artwork"] = value.artwork.has_value() ? ref_text(value.ref)
                                               : std::string();
    Json::Value track_list(Json::arrayValue);
      for (const media_library::Track &track : tracks) {
      Json::Value item;
      item["id"] = ref_text(track.ref);
      item["title"] = track.title;
      item["track_no"] = track.track_no.value_or(0);
      item["disc_no"] = track.disc_no.value_or(0);
      item["duration_ms"] = track.duration_ms.value_or(std::int64_t{0});
      track_list.append(std::move(item));
    }
    out["tracks"] = std::move(track_list);
    return jsonResponse(200, json_util::dump(out));
  });

  MUSICD_ROUTE(app, "/api/album/<int>").methods(drogon::Delete)([](int id) {
    try {
      repo::AlbumRepo album_repo(db::mainSession());
      if (!album_repo.byId(id)) {
        return jsonResponse(404, "{\"erro\":true}");
      }
      db::Session &db = db::mainSession();

      int removed = 0;
      {
        const auto count =
            db.query("SELECT COUNT(*) FROM track WHERE album_id = ?",
                     {static_cast<std::int64_t>(id)});
        if (!count.rows.empty()) {
          removed = static_cast<int>(intAt(count.rows.front(), 0));
        }
      }
      db.execute("DELETE FROM track WHERE album_id = ?",
                 {static_cast<std::int64_t>(id)});
      db.execute(schema::sql::kAlbumDelete, {static_cast<std::int64_t>(id)});

      Json::Value out;
      out["status"] = "ok";
      out["tracks_removed"] = removed;
      return jsonResponse(200, json_util::dump(out));
    } catch (const std::exception &e) {
      return jsonResponse(500, "{\"erro\":true}");
    }
  });

  MUSICD_ROUTE(app, "/api/album/<int>/update")
      .methods(drogon::Post)([](const http_server::RequestPtr &req, int id) {
        try {
          repo::AlbumRepo album_repo(db::mainSession());
          auto album = album_repo.byId(id);
          if (!album) {
            return jsonResponse(404, "{\"erro\":true}");
          }

          const Json::Value body = json_util::parseOrNull(req->body());
          if (body.isNull()) {
            return jsonResponse(400, "{\"erro\":true}");
          }

          db::Session &db = db::mainSession();

          const std::string new_name =
              body.isMember("name") ? body["name"].asString() : album->name;

          std::vector<std::string> artist_names;
          if (body.isMember("album_artist")) {
            artist_names = metadata::splitArtists(body["album_artist"].asString());
          } else {
            repo::ArtistRepo artist_repo(db::mainSession());
            for (const int aid : album->artist_ids) {
              if (auto a = artist_repo.byId(aid)) {
                artist_names.push_back(a->name);
              }
            }
          }
          const std::string key = artistKeyOf(artist_names);
          const std::vector<int> artist_ids = ensureArtistIds(db, artist_names);

          int existing = 0;
          {
            const auto query =
                db.query(schema::sql::kAlbumByKey, {new_name, key});
            if (!query.rows.empty()) {
              existing = static_cast<int>(intAt(query.rows.front(), 0));
            }
          }
          const int target = (existing != 0 && existing != id) ? existing : id;

          if (target != id) {
            db.execute(schema::sql::kTrackReassignAlbum,
                       {static_cast<std::int64_t>(target),
                        static_cast<std::int64_t>(id)});

            const auto count =
                db.query("SELECT COUNT(*) FROM track WHERE album_id = ?",
                         {static_cast<std::int64_t>(id)});
            if (!count.rows.empty() && intAt(count.rows.front(), 0) == 0) {
              db.execute(schema::sql::kAlbumDelete,
                         {static_cast<std::int64_t>(id)});
            }
          } else {
            db.execute(schema::sql::kAlbumUpdateNameKey,
                       {new_name, key, static_cast<std::int64_t>(id)});
          }

          setAlbumArtists(db, target, artist_ids);

          if (body.isMember("year")) {
            db.execute(schema::sql::kAlbumUpdateYear,
                       {static_cast<std::int64_t>(body["year"].asInt64()),
                        static_cast<std::int64_t>(target)});
          }
          if (body.isMember("cover_path")) {
            // 仅记录外部写入方给出的路径，本进程不再读取它。
            const std::string cover_value = body["cover_path"].asString();
            db.execute(schema::sql::kAlbumUpdateCover,
                       {cover_value, static_cast<std::int64_t>(target)});
          }

          Json::Value out;
          out["status"] = "ok";
          out["album_id"] = target;
          out["merged"] = (target != id);
          return jsonResponse(200, json_util::dump(out));
        } catch (const std::exception &) {
          return jsonResponse(409, "{\"erro\":true,\"reason\":\"conflict\"}");
        }
      });

  MUSICD_ROUTE(app, "/api/artist/<string>")([](std::string id_text) {
    // 艺术家与专辑艺术家是两种引用，同一个底层艺术家两边都能打开。
    const std::optional<media_library::SourceRef> parsed =
        media_library::parse_ref(id_text);
    if (!parsed.has_value() ||
        (parsed->entity_type != media_library::EntityType::Artist &&
         parsed->entity_type != media_library::EntityType::AlbumArtist)) {
      return jsonResponse(404, "{\"erro\":true}");
    }
    const media_library::SourceRef ref =
        parsed->entity_type == media_library::EntityType::AlbumArtist
            ? media_library::as_artist_ref(*parsed)
            : *parsed;
    const auto artist = media_library::media_router().get_artist(ref, {});
    if (!artist.ok()) {
      return jsonResponse(404, "{\"erro\":true}");
    }
    const media_library::Artist &value = artist.value().value;
    const std::vector<media_library::Album> albums =
        fetch_all<media_library::Album>(
            [ref](const media_library::PageRequest &page) {
              return media_library::media_router().list_artist_albums(ref, page,
                                                                      {});
            });

    Json::Value out;
    out["id"] = ref_text(value.ref);
    out["name"] = value.name;
    out["sort_name"] = value.sort_name;
    out["artwork"] = value.artwork.has_value() ? ref_text(value.ref)
                                               : std::string();
    Json::Value album_list(Json::arrayValue);
      for (const media_library::Album &album : albums) {
      Json::Value item;
      item["id"] = ref_text(album.ref);
      item["name"] = album.title;
      item["year"] = album.year.value_or(0);
      album_list.append(std::move(item));
    }
    out["albums"] = std::move(album_list);
    return jsonResponse(200, json_util::dump(out));
  });


  MUSICD_ROUTE(app, "/api/playlists/refresh").methods(drogon::Post)([] {
    const auto directory = media_library::playlist_directory_ptr();
    if (directory == nullptr) {
      return jsonResponse(503, "{\"erro\":true}");
    }
    const auto refreshed = directory->refresh_playlists("", {});
    if (!refreshed.ok()) {
      return jsonResponse(500, "{\"erro\":true}");
    }
    auto listed = directory->list_playlists(
        media_library::PageRequest{std::nullopt, 1000}, {});
    Json::Value out;
    int playlists = 0;
    long long songs = 0;
    if (listed.ok()) {
      playlists = static_cast<int>(listed.value().items.size());
      for (const auto &item : listed.value().items) {
        songs += item.value.song_count;
      }
    }
    out["playlists"] = playlists;
    out["songs"] = static_cast<Json::Int64>(songs);
    out["matched"] = static_cast<Json::Int64>(songs);
    out["unmatched"] = Json::Value(Json::arrayValue);
    return jsonResponse(200, json_util::dump(out));
  });

  MUSICD_ROUTE(app, "/api/playlists")([] {
    const auto directory = media_library::playlist_directory_ptr();
    if (directory == nullptr) {
      return jsonResponse(503, "{\"erro\":true}");
    }
    auto result = directory->list_playlists(
        media_library::PageRequest{std::nullopt, 1000}, {});
    if (!result.ok()) {
      return jsonResponse(503, "{\"erro\":true}");
    }
    Json::Value out(Json::arrayValue);
    for (const auto &item : result.value().items) {
      out.append(playlistSummaryJson(item.value));
    }
    return jsonResponse(200, json_util::dump(out));
  });

  MUSICD_ROUTE(app, "/api/playlists")
      .methods(drogon::Post)([](const http_server::RequestPtr &req) {
        const Json::Value json = json_util::parseOrNull(req->body());
        if (json.isNull() || !json.isMember("name")) {
          return jsonResponse(400, "{\"erro\":true}");
        }
        const auto directory = media_library::playlist_directory_ptr();
        if (directory == nullptr) {
          return jsonResponse(503, "{\"erro\":true}");
        }
        const std::string name = json["name"].asString();
        const std::string description =
            json.isMember("description") ? json["description"].asString() : "";
        auto created =
            directory->create_playlist("", name, description, {});
        if (!created.ok()) {
          return jsonResponse(400, "{\"erro\":true}");
        }
        return jsonResponse(
            200, json_util::dump(playlistDetailJson(created.value().value)));
      });

  MUSICD_ROUTE(app, "/api/playlists/<string>")(
      [](const http_server::RequestPtr &, std::string id) {
        const auto directory = media_library::playlist_directory_ptr();
        if (directory == nullptr) {
          return jsonResponse(503, "{\"erro\":true}");
        }
        media_library::PlaylistRef ref;
        ref.entity_type = media_library::EntityType::Playlist;
        ref.entity_id = id;
        auto result = directory->get_playlist(ref, {});
        if (!result.ok()) {
          return jsonResponse(404, "{\"erro\":true}");
        }
        return jsonResponse(
            200, json_util::dump(playlistDetailJson(result.value().value)));
      });

  MUSICD_ROUTE(app, "/api/playlists/<string>")
      .methods(drogon::Delete)([](const http_server::RequestPtr &,
                                  std::string id) {
        const auto directory = media_library::playlist_directory_ptr();
        if (directory == nullptr) {
          return jsonResponse(503, "{\"erro\":true}");
        }
        media_library::PlaylistRef ref;
        ref.entity_type = media_library::EntityType::Playlist;
        ref.entity_id = id;
        if (!directory->delete_playlist(ref, {}).ok()) {
          return jsonResponse(404, "{\"erro\":true}");
        }
        return jsonResponse(200, "{\"status\":\"ok\"}");
      });

  MUSICD_ROUTE(app, "/api/playlists/<string>/songs")
      .methods(drogon::Post)([](const http_server::RequestPtr &req,
                                std::string id) {
        const Json::Value json = json_util::parseOrNull(req->body());
        if (json.isNull()) {
          return jsonResponse(400, "{\"erro\":true}");
        }
        const auto directory = media_library::playlist_directory_ptr();
        if (directory == nullptr) {
          return jsonResponse(503, "{\"erro\":true}");
        }
        std::vector<media_library::TrackRef> tracks;
        media_library::TrackRef track;
        if (json.isMember("trackId")) {
          track.library_id = local_library_id();
          track.entity_type = media_library::EntityType::Track;
          track.entity_id =
              std::to_string(json["trackId"].asInt64());
        } else if (json.isMember("path")) {
          const auto rows = db::mainSession().query(
              "SELECT id FROM track WHERE path = ?",
              {json["path"].asString()});
          if (rows.rows.empty()) {
            return jsonResponse(
                400, "{\"erro\":true,\"reason\":\"track path not found\"}");
          }
          track.library_id = local_library_id();
          track.entity_type = media_library::EntityType::Track;
          track.entity_id = std::to_string(intAt(rows.rows.front(), 0));
        } else {
          return jsonResponse(
              400, "{\"erro\":true,\"reason\":\"missing path or trackId\"}");
        }
        tracks.push_back(std::move(track));

        media_library::PlaylistRef ref;
        ref.entity_type = media_library::EntityType::Playlist;
        ref.entity_id = id;
        auto added = directory->add_tracks(ref, tracks, std::nullopt, {});
        if (!added.ok()) {
          return jsonResponse(400, "{\"erro\":true}");
        }
        return jsonResponse(
            200, json_util::dump(playlistDetailJson(added.value().value)));
      });

  MUSICD_ROUTE(app, "/api/playlists/<string>/songs/<int>")
      .methods(drogon::Delete)([](const http_server::RequestPtr &,
                                  std::string id, int index) {
        const auto directory = media_library::playlist_directory_ptr();
        if (directory == nullptr) {
          return jsonResponse(503, "{\"erro\":true}");
        }
        media_library::PlaylistRef ref;
        ref.entity_type = media_library::EntityType::Playlist;
        ref.entity_id = id;
        const std::vector<std::size_t> indices{
            static_cast<std::size_t>(index)};
        if (!directory->remove_tracks(ref, indices, {}).ok()) {
          return jsonResponse(404, "{\"erro\":true}");
        }
        return jsonResponse(200, "{\"status\":\"ok\"}");
      });

  MUSICD_ROUTE(app, "/api/album/<string>/cover")
      .methods(drogon::Get, drogon::Head)
      .async([](const http_server::RequestPtr &req,
                std::function<void(const http_server::ResponsePtr &)> callback,
                std::string id_text) {
        const std::optional<media_library::SourceRef> ref =
            api_ref(id_text, media_library::EntityType::Album);
        if (!ref.has_value()) {
          callback(jsonResponse(404, "{\"erro\":true}"));
          return;
        }
        media_library::ArtworkRef artwork;
        artwork.owner = *ref;
        stream_http::serve_artwork_async(
            req, artwork, req->isHead(), stream_http::Protocol::Native,
            std::move(callback));
      });

  MUSICD_ROUTE(app, "/api/track/<int>/file")
      .methods(drogon::Get, drogon::Head)
      .async([](const http_server::RequestPtr &req,
                std::function<void(const http_server::ResponsePtr &)> callback,
                int id) {
        // TODO(legacy): 对外 id 仍是库内 int；改走 SourceRef 后这条路由可删除。
        const auto ref = media_library::compat_ref_for(
            media_library::EntityType::Track, id);
        if (!ref) {
          callback(jsonResponse(404, "{\"erro\":true}"));
          return;
        }
        stream_http::serve_track_async(req, *ref, req->isHead(),
                                       stream_http::Protocol::Native,
                                       std::move(callback));
      });

  MUSICD_ROUTE(app, "/api/track/<int>/play")
      .methods(drogon::Post)([](int id) {
        repo::TrackRepo repo(db::mainSession());
        if (repo.recordPlay(id)) {
          return jsonResponse(200, "{\"status\":\"ok\"}");
        }
        return jsonResponse(404, "{\"erro\":true}");
      });

  MUSICD_ROUTE(app, "/api/track/<string>/lyrics")([](std::string id_text) {
    const std::optional<media_library::SourceRef> ref =
        api_ref(id_text, media_library::EntityType::Track);
    if (!ref.has_value()) {
      return jsonResponse(404, "{\"erro\":true}");
    }
    Json::Value out;
    out["text"] = "";
    out["synced"] = false;
    const auto lyrics = media_library::media_router().resolve_lyrics(*ref, {});
    if (lyrics.ok()) {
      const auto &value = lyrics.value().value;
      media_library::LyricsTtmlMeta meta;
      const auto track =
          media_library::media_router().resolve_track(*ref, {});
      if (track.ok()) {
        const media_library::Track &info = track.value().value;
        meta.music_name = info.title;
        if (info.album.has_value()) {
          meta.album = info.album->title;
        }
        for (const media_library::ArtistLink &artist : info.artists) {
          meta.artists.push_back(artist.name);
        }
        meta.duration_ms = info.duration_ms;
      }
      out["text"] = media_library::lyrics_to_ttml(value, meta);
      out["synced"] = media_library::is_synced(value);
    }
    return jsonResponse(200, json_util::dump(out));
  });

  MUSICD_ROUTE(app, "/api/track/<int>/lyrics")
      .methods(drogon::Post)([](const http_server::RequestPtr &req, int id) {
        repo::TrackRepo repo(db::mainSession());
        if (!repo.byId(id)) {
          return jsonResponse(404, "{\"erro\":true}");
        }
        const Json::Value body = json_util::parseOrNull(req->body());
        if (body.isNull() || !body.isMember("text")) {
          return jsonResponse(400, "{\"erro\":true}");
        }
        const std::string text = body["text"].asString();
        db::Session &db = db::mainSession();
        if (text.empty()) {
          db.execute("DELETE FROM track_lyrics WHERE track_id = ?",
                     {static_cast<std::int64_t>(id)});
        } else {
          db.execute(schema::sql::trackLyricsUpsert(db.dialect()),
                     {static_cast<std::int64_t>(id), text,
                      static_cast<std::int64_t>(
                          metadata::isSyncedLyrics(text) ? 1 : 0)});
        }
        return jsonResponse(200, "{\"status\":\"ok\"}");
      });

  MUSICD_ROUTE(app, "/api/track/<int>/update")
      .methods(drogon::Post)([](const http_server::RequestPtr &req, int id) {
        const Json::Value json = json_util::parseOrNull(req->body());
        if (json.isNull()) {
          return jsonResponse(400, "{\"erro\":true}");
        }

        repo::TrackRepo repo(db::mainSession());
        auto track = repo.byId(id);
        if (!track) {
          return jsonResponse(404, "{\"erro\":true}");
        }

        repo::Track t = *track;
        if (json.isMember("title")) {
          t.title = json["title"].asString();
        }
        db::Session &db = db::mainSession();
        repo::ArtistRepo artist_repo(db::mainSession());
        repo::AlbumRepo album_repo(db::mainSession());

        std::vector<std::string> artist_names;
        if (json.isMember("artist")) {
          artist_names = metadata::splitArtists(json["artist"].asString());
        }

        std::vector<std::string> album_artist_names;
        if (json.isMember("album_artist")) {
          album_artist_names = metadata::splitArtists(json["album_artist"].asString());
        } else if (!artist_names.empty()) {
          album_artist_names = artist_names;
        }

        std::string album_name;
        if (json.isMember("album")) {
          album_name = json["album"].asString();
        }

        if (!artist_names.empty()) {
          setTrackArtists(db, id, ensureArtistIds(db, artist_names));
        }

        if (json.isMember("album") || json.isMember("album_artist")) {
          if (album_name.empty() && t.album_id > 0) {
            if (auto a = album_repo.byId(t.album_id)) {
              album_name = a->name;
            }
          }
          if (album_artist_names.empty() && t.album_id > 0) {
            for (const int aid : album_repo.artistIdsByAlbumId(t.album_id)) {
              if (auto a = artist_repo.byId(aid)) {
                album_artist_names.push_back(a->name);
              }
            }
          }
          const int album_id =
              ensureAlbumId(db, album_name, artistKeyOf(album_artist_names));
          if (album_id != 0) {
            t.album_id = album_id;
            setAlbumArtists(db, album_id,
                            ensureArtistIds(db, album_artist_names));
          }
        }
        if (json.isMember("year") && t.album_id > 0) {
          db.execute(schema::sql::kAlbumUpdateYear,
                     {static_cast<std::int64_t>(json["year"].asInt64()),
                      static_cast<std::int64_t>(t.album_id)});
        }
        if (json.isMember("genre")) {
          std::string genre_name = json["genre"].asString();
          db.execute("DELETE FROM track_genre WHERE track_id = ?",
                     {static_cast<std::int64_t>(id)});
          if (!genre_name.empty()) {
            db.execute(schema::sql::genreInsert(db.dialect()), {genre_name});
            const auto query =
                db.query(schema::sql::kGenreByName, {genre_name});
            if (!query.rows.empty()) {
              db.execute(schema::sql::trackGenreInsert(db.dialect()),
                         {static_cast<std::int64_t>(id),
                          intAt(query.rows.front(), 0)});
            }
          }
        }
        if (json.isMember("disc_no")) {
          t.disc_no = json["disc_no"].asInt64();
        }
        if (json.isMember("track_no")) {
          t.track_no = json["track_no"].asInt64();
        }
        if (json.isMember("duration_ms")) {
          t.duration_ms = json["duration_ms"].asInt64();
        }
        if (json.isMember("bitrate")) {
          t.bitrate = json["bitrate"].asInt64();
        }
        if (json.isMember("sample_rate")) {
          t.sample_rate = json["sample_rate"].asInt64();
        }
        if (json.isMember("channels")) {
          t.channels = json["channels"].asInt64();
        }
        if (json.isMember("format")) {
          t.format = json["format"].asString();
        }
        if (json.isMember("size_bytes")) {
          t.size_bytes = json["size_bytes"].asInt64();
        }
        if (json.isMember("mtime")) {
          t.mtime = json["mtime"].asInt64();
        }
        if (json.isMember("rating")) {
          t.rating = json["rating"].asInt64();
        }

        repo.updatePartial(t);
        return jsonResponse(200, "{\"status\":\"ok\"}");
      });

  std::cout << "[boot] 生效端口 主=" << cfg.port << " Jellyfin="
            << (cfg.jellyfin_enabled ? std::to_string(cfg.jellyfin_port)
                                     : std::string("off"))
            << " Subsonic="
            << (cfg.subsonic.enabled ? std::to_string(cfg.subsonic.port)
                                     : std::string("off"))
            << std::endl;

  // 三个服务共用进程内唯一的 Drogon app：入站按本地端口加路由前缀，
  // 各端口的路由互不串扰。
  http_server::installPortRouting();
  http_server::installErrorPages();
  if (cfg.jellyfin_enabled) {
    jellyfin::mount(cfg);
  }
  if (cfg.subsonic.enabled) {
    subsonic::mount(cfg);
  }

  http_server::listen(cfg.port);
  if (cfg.jellyfin_enabled) {
    http_server::listen(cfg.jellyfin_port);
  }
  if (cfg.subsonic.enabled) {
    http_server::listen(cfg.subsonic.port);
  }
  http_server::setWorkerThreads(8);
  http_server::setQuietLogging();

  drogon::app().run();

  // 关停顺序：先停入站（run 已返回），再关阻塞池，最后关下游依赖；
  // 否则 worker 会在存储/媒体库已经拆掉之后继续写响应。
  http_server::stopRequestPool();
  stream_http::Scheduler::instance().stop();
  // 插件先于媒体库关闭：runner 的 discard 会从 registry 移除 Lua 库并释放
  // 回调，避免 MediaRuntime 关闭时仍持有已失效的 Lua 引用。
  if (plugin_host) {
    plugin_host->close();
    plugin_host.reset();
  }
  // MediaRuntime 析构会按注册逆序关闭全部库，再关闭共享缓存。
  media_runtime.reset();
  return 0;
}
