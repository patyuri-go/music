#include "core/config_file.h"

#include <json/json.h>

#include "core/config.h"
#include "core/json_util.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace config {
namespace {

namespace fs = std::filesystem;

using Field = std::pair<std::string, std::string>;

std::string spaces(int depth) { return std::string(depth * 2, ' '); }

std::string json_bool(bool value) { return value ? "true" : "false"; }

std::string json_int(long long value) { return std::to_string(value); }

std::string json_uint(unsigned long long value) {
  return std::to_string(value);
}

std::string object(int indent, const std::vector<Field> &fields) {
  if (fields.empty()) {
    return "{}";
  }
  std::string out = "{\n";
  for (std::size_t i = 0; i < fields.size(); ++i) {
    out += spaces(indent + 1);
    out += json_util::quote(fields[i].first);
    out += ": ";
    out += fields[i].second;
    if (i + 1 < fields.size()) {
      out += ",";
    }
    out += "\n";
  }
  out += spaces(indent);
  out += "}";
  return out;
}

std::string array(int indent, const std::vector<std::string> &items) {
  if (items.empty()) {
    return "[]";
  }
  std::string out = "[\n";
  for (std::size_t i = 0; i < items.size(); ++i) {
    out += spaces(indent + 1);
    out += items[i];
    if (i + 1 < items.size()) {
      out += ",";
    }
    out += "\n";
  }
  out += spaces(indent);
  out += "]";
  return out;
}

std::string pretty_json(const Json::Value &value, int indent) {
  switch (value.type()) {
  case Json::nullValue:
    return "null";
  case Json::booleanValue:
    return json_bool(value.asBool());
  case Json::intValue:
    return json_int(value.asInt64());
  case Json::uintValue:
    return json_uint(value.asUInt64());
  case Json::realValue:
    return json_util::dump(value);
  case Json::stringValue:
    return json_util::quote(value.asString());
  case Json::arrayValue: {
    std::vector<std::string> items;
    items.reserve(value.size());
    for (const Json::Value &item : value) {
      items.push_back(pretty_json(item, indent + 1));
    }
    return array(indent, items);
  }
  case Json::objectValue: {
    std::vector<Field> fields;
    for (const std::string &key : value.getMemberNames()) {
      fields.emplace_back(key, pretty_json(value[key], indent + 1));
    }
    return object(indent, fields);
  }
  }
  return "null";
}

std::string object_with_unknown(
    int indent, const std::vector<Field> &known,
    const Json::Value *original,
    const std::unordered_set<std::string> &known_keys) {
  std::vector<Field> fields = known;
  if (original != nullptr && original->isObject()) {
    for (const std::string &key : original->getMemberNames()) {
      if (known_keys.count(key) != 0) {
        continue;
      }
      fields.emplace_back(key, pretty_json((*original)[key], indent + 1));
    }
  }
  return object(indent, fields);
}

Json::Value member_or_null(const Json::Value &parent, const char *key) {
  if (!parent.isObject() || !parent.isMember(key)) {
    return Json::Value(Json::nullValue);
  }
  return parent[key];
}

std::string serialize_library(const LibraryConfig &library, int indent) {
  std::vector<Field> fields;
  fields.emplace_back("id", json_util::quote(library.id));
  fields.emplace_back("type", json_util::quote(library.type));
  fields.emplace_back("display_name", json_util::quote(library.display_name));
  fields.emplace_back("enabled", json_bool(library.enabled));

  if (library.type == "local") {
    const auto &options = std::get<LocalLibraryConfig>(library.options);
    fields.emplace_back("playlist_dir", json_util::quote(
                                            options.playlist_dir.string()));
    fields.emplace_back("metadata_ttl_ms", json_int(options.metadata_ttl_ms));
    fields.emplace_back("storage_host", json_util::quote(options.storage_host));
    fields.emplace_back("storage_port", json_int(options.storage_port));
    fields.emplace_back("storage_scheme",
                        json_util::quote(options.storage_scheme));
    fields.emplace_back("storage_timeout_ms",
                        json_int(options.storage_timeout_ms));
  } else {
    const auto &options = std::get<NeteaseConfig>(library.options);
    fields.emplace_back("api_base", json_util::quote(options.api_base));
    if (!options.cookie.empty()) {
      fields.emplace_back("cookie", json_util::quote(options.cookie));
    }
    fields.emplace_back("default_level",
                        json_util::quote(options.default_level));
    if (!options.uid.empty()) {
      fields.emplace_back("uid", json_util::quote(options.uid));
    }
    fields.emplace_back("timeout_ms", json_int(options.timeout_ms));
    fields.emplace_back("metadata_ttl_ms", json_int(options.metadata_ttl_ms));
    fields.emplace_back("max_concurrency", json_int(options.max_concurrency));
    fields.emplace_back("min_request_interval_ms",
                        json_int(options.min_request_interval_ms));
    if (!options.real_ip.empty()) {
      fields.emplace_back("real_ip", json_util::quote(options.real_ip));
    }
  }
  return object(indent, fields);
}

std::string serialize_config(const Config &config, const Json::Value &original) {
  const Json::Value db_original = member_or_null(original, "db");
  const Json::Value postgres_original =
      db_original.isObject() && db_original.isMember("PostgreSQL")
          ? db_original["PostgreSQL"]
          : (db_original.isObject() && db_original.isMember("postgresql")
                 ? db_original["postgresql"]
                 : member_or_null(db_original, "postgres"));

  const auto &pg = config.database.postgres;
  std::vector<Field> pg_fields;
  pg_fields.emplace_back("url", json_util::quote(pg.url));
  pg_fields.emplace_back("user", json_util::quote(pg.user));
  pg_fields.emplace_back("password", json_util::quote(pg.password));
  pg_fields.emplace_back("dbname", json_util::quote(pg.dbname));
  pg_fields.emplace_back("password_env", json_util::quote(pg.password_env));
  pg_fields.emplace_back("sslmode", json_util::quote(pg.sslmode));
  pg_fields.emplace_back("connect_timeout_seconds",
                         json_int(pg.connect_timeout_seconds));
  const std::string postgres = object_with_unknown(
      2, pg_fields, &postgres_original,
      {"url", "user", "password", "dbname", "password_env", "sslmode",
       "connect_timeout_seconds"});

  std::vector<Field> db_fields;
  db_fields.emplace_back("PostgreSQL", postgres);
  const std::string db = object_with_unknown(
      1, db_fields, &db_original,
      {"PostgreSQL", "postgresql", "postgres"});

  const Json::Value transcode_original = member_or_null(original, "transcode");
  std::vector<Field> transcode_fields;
  transcode_fields.emplace_back("enabled", json_bool(config.transcode_enabled));
  const std::string transcode = object_with_unknown(
      1, transcode_fields, &transcode_original, {"enabled"});

  const Json::Value jellyfin_original = member_or_null(original, "jellyfin");
  std::vector<Field> jellyfin_fields;
  jellyfin_fields.emplace_back("enabled", json_bool(config.jellyfin_enabled));
  jellyfin_fields.emplace_back("port", json_int(config.jellyfin_port));
  jellyfin_fields.emplace_back("server_name",
                               json_util::quote(config.jellyfin_server_name));
  const std::string jellyfin = object_with_unknown(
      1, jellyfin_fields, &jellyfin_original,
      {"enabled", "port", "server_name"});

  const Json::Value subsonic_original = member_or_null(original, "subsonic");
  std::vector<Field> subsonic_fields;
  subsonic_fields.emplace_back("enabled", json_bool(config.subsonic.enabled));
  subsonic_fields.emplace_back("port", json_int(config.subsonic.port));
  subsonic_fields.emplace_back("server_name",
                               json_util::quote(config.subsonic.server_name));
  subsonic_fields.emplace_back("default_page_size",
                               json_int(config.subsonic.default_page_size));
  subsonic_fields.emplace_back("log_requests",
                               json_bool(config.subsonic.log_requests));
  subsonic_fields.emplace_back(
      "cors_allow_origin",
      json_util::quote(config.subsonic.cors_allow_origin));
  const std::string subsonic = object_with_unknown(
      1, subsonic_fields, &subsonic_original,
      {"enabled", "port", "server_name", "default_page_size", "log_requests",
       "cors_allow_origin"});

  const Json::Value image_original = member_or_null(original, "image_cache");
  std::vector<Field> image_fields;
  image_fields.emplace_back("enabled", json_bool(config.image_cache.enabled));
  image_fields.emplace_back("dir",
                            json_util::quote(config.image_cache.dir.string()));
  image_fields.emplace_back(
      "max_bytes",
      json_uint(static_cast<unsigned long long>(config.image_cache.max_bytes)));
  image_fields.emplace_back("revalidate_interval_ms",
                            json_int(config.image_cache.revalidate_interval_ms));
  image_fields.emplace_back("revalidate_workers",
                            json_int(config.image_cache.revalidate_workers));
  image_fields.emplace_back(
      "revalidate_queue_capacity",
      json_int(config.image_cache.revalidate_queue_capacity));
  image_fields.emplace_back("gc_interval_seconds",
                            json_int(config.image_cache.gc_interval_seconds));
  const std::string image_cache = object_with_unknown(
      1, image_fields, &image_original,
      {"enabled", "dir", "max_bytes", "revalidate_interval_ms",
       "revalidate_workers", "revalidate_queue_capacity",
       "gc_interval_seconds"});

  const Json::Value stream_original = member_or_null(original, "http_stream");
  std::vector<Field> stream_fields;
  stream_fields.emplace_back("audio_workers",
                             json_int(config.http_stream.audio_workers));
  stream_fields.emplace_back("audio_queue",
                             json_int(config.http_stream.audio_queue));
  stream_fields.emplace_back("image_workers",
                             json_int(config.http_stream.image_workers));
  stream_fields.emplace_back("image_queue",
                             json_int(config.http_stream.image_queue));
  stream_fields.emplace_back("send_timeout_ms",
                             json_int(config.http_stream.send_timeout_ms));
  stream_fields.emplace_back("setup_timeout_ms",
                             json_int(config.http_stream.setup_timeout_ms));
  stream_fields.emplace_back(
      "upstream_buffer_bytes",
      json_int(config.http_stream.upstream_buffer_bytes));
  const std::string http_stream = object_with_unknown(
      1, stream_fields, &stream_original,
      {"audio_workers", "audio_queue", "image_workers", "image_queue",
       "send_timeout_ms", "setup_timeout_ms", "upstream_buffer_bytes"});

  const Json::Value pool_original = member_or_null(original, "http_api_pool");
  std::vector<Field> pool_fields;
  pool_fields.emplace_back(
      "request_timeout_ms",
      json_int(config.http_api_pool.request_timeout_ms));
  pool_fields.emplace_back("request_workers",
                           json_int(config.http_api_pool.request_workers));
  pool_fields.emplace_back("request_queue",
                           json_int(config.http_api_pool.request_queue));
  const std::string http_api_pool = object_with_unknown(
      1, pool_fields, &pool_original,
      {"request_timeout_ms", "request_workers", "request_queue"});

  const Json::Value plugin_pool_original =
      member_or_null(original, "plugin_api_pool");
  std::vector<Field> plugin_pool_fields;
  plugin_pool_fields.emplace_back("workers",
                                  json_int(config.plugin_api_pool.workers));
  plugin_pool_fields.emplace_back("queue",
                                  json_int(config.plugin_api_pool.queue));
  plugin_pool_fields.emplace_back(
      "timeout_ms", json_int(config.plugin_api_pool.timeout_ms));
  const std::string plugin_api_pool = object_with_unknown(
      1, plugin_pool_fields, &plugin_pool_original,
      {"workers", "queue", "timeout_ms"});

  std::vector<std::string> libraries;
  libraries.reserve(config.libraries.size());
  for (const LibraryConfig &library : config.libraries) {
    libraries.push_back(serialize_library(library, 2));
  }

  const Json::Value playlist_original =
      member_or_null(original, "playlist_cache");
  std::vector<Field> playlist_fields;
  playlist_fields.emplace_back("playlist_ttl",
                               json_int(config.playlist_cache.playlist_ttl.count()));
  playlist_fields.emplace_back("track_ttl",
                               json_int(config.playlist_cache.track_ttl.count()));
  playlist_fields.emplace_back(
      "workers", json_uint(config.playlist_cache.workers));
  playlist_fields.emplace_back(
      "queue_capacity", json_uint(config.playlist_cache.queue_capacity));
  const std::string playlist_cache = object_with_unknown(
      1, playlist_fields, &playlist_original,
      {"playlist_ttl", "track_ttl", "workers", "queue_capacity"});

  std::vector<Field> priority_aspects;
  priority_aspects.reserve(config.library_priority.size());
  for (const auto &aspect : config.library_priority) {
    std::vector<Field> entries;
    entries.reserve(aspect.second.size());
    for (const auto &entry : aspect.second) {
      entries.emplace_back(entry.first, json_int(entry.second));
    }
    priority_aspects.emplace_back(aspect.first, object(2, entries));
  }
  const std::string library_priority = object(1, priority_aspects);

  std::vector<Field> top;
  top.emplace_back("db", db);
  top.emplace_back("static_dir", json_util::quote(config.static_dir.string()));
  top.emplace_back("plugins_dir",
                   json_util::quote(config.plugins_dir.string()));
  top.emplace_back("strict_plugins", json_bool(config.strict_plugins));
  top.emplace_back("main_port", json_int(config.port));
  top.emplace_back("page_size", json_int(config.page_size));
  top.emplace_back("transcode", transcode);
  top.emplace_back("jellyfin", jellyfin);
  top.emplace_back("subsonic", subsonic);
  top.emplace_back("image_cache", image_cache);
  top.emplace_back("http_stream", http_stream);
  top.emplace_back("http_api_pool", http_api_pool);
  top.emplace_back("plugin_api_pool", plugin_api_pool);
  top.emplace_back("libraries", array(1, libraries));
  top.emplace_back("playlist_cache", playlist_cache);
  top.emplace_back("library_priority", library_priority);

  return object_with_unknown(
             0, top, &original,
             {"db", "static_dir", "plugins_dir", "strict_plugins",
              "main_port", "page_size", "transcode",
              "jellyfin", "subsonic", "image_cache", "http_stream",
              "http_api_pool", "plugin_api_pool", "libraries",
              "playlist_cache", "library_priority"}) +
         "\n";
}

void log_skip(const fs::path &path, const char *reason) {
  std::cerr << "[config] 跳过写回 " << path.string() << ": " << reason << "\n";
}

void atomic_write(const fs::path &path, const std::string &text) {
  struct stat statbuf {};
  mode_t mode = 0600;
  if (::stat(path.c_str(), &statbuf) == 0) {
    mode = statbuf.st_mode & 0777;
  }

  static std::atomic<unsigned long long> sequence{0};
  const std::string temp =
      path.string() + ".tmp." + std::to_string(::getpid()) + "." +
      std::to_string(sequence.fetch_add(1));

  int fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
  if (fd < 0) {
    std::cerr << "[config] 无法创建临时文件 " << temp << ": "
              << std::strerror(errno) << "\n";
    return;
  }

  auto fail = [&](const char *what) {
    const int saved = errno;
    ::close(fd);
    ::unlink(temp.c_str());
    std::cerr << "[config] 写回配置失败(" << what << ") " << path.string()
              << ": " << std::strerror(saved) << "\n";
  };

  if (::fchmod(fd, mode) != 0) {
    fail("fchmod");
    return;
  }

  std::size_t offset = 0;
  while (offset < text.size()) {
    const ssize_t written =
        ::write(fd, text.data() + offset, text.size() - offset);
    if (written < 0) {
      if (errno == EINTR) {
        continue;
      }
      fail("write");
      return;
    }
    if (written == 0) {
      errno = EIO;
      fail("write");
      return;
    }
    offset += static_cast<std::size_t>(written);
  }

  if (::fsync(fd) != 0) {
    fail("fsync");
    return;
  }
  if (::close(fd) != 0) {
    fd = -1;
    ::unlink(temp.c_str());
    std::cerr << "[config] 写回配置失败(close) " << path.string() << ": "
              << std::strerror(errno) << "\n";
    return;
  }
  fd = -1;

  if (::rename(temp.c_str(), path.c_str()) != 0) {
    const int saved = errno;
    ::unlink(temp.c_str());
    std::cerr << "[config] 写回配置失败(rename) " << path.string() << ": "
              << std::strerror(saved) << "\n";
    return;
  }

  const fs::path parent = path.parent_path();
  const std::string dir = parent.empty() ? "." : parent.string();
  const int dir_fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (dir_fd >= 0) {
    ::fsync(dir_fd);
    ::close(dir_fd);
  }
}

void write_config(const fs::path &path, const Config &config) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    log_skip(path, "文件不存在或不可读");
    return;
  }
  std::stringstream buffer;
  buffer << input.rdbuf();
  auto parsed = json_util::parse(buffer.str());
  if (!parsed || !parsed->isObject()) {
    log_skip(path, "原文件不是合法 JSON 对象");
    return;
  }
  atomic_write(path, serialize_config(config, *parsed));
}

} // namespace

class FileConfigPersister::Impl {
public:
  Impl(fs::path path, std::chrono::milliseconds debounce)
      : path_(std::move(path)), debounce_(debounce),
        worker_(&Impl::run, this) {}

  ~Impl() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stopping_ = true;
      pending_.reset();
    }
    cv_.notify_all();
    if (worker_.joinable()) {
      worker_.join();
    }
  }

  musicd::Status save(std::shared_ptr<const Config> config) {
    if (!config) {
      return musicd::Status::failure(musicd::Error::make(
          musicd::ErrorCode::InvalidRequest, "配置快照不能为空"));
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopping_) {
        return musicd::Status::failure(musicd::Error::make(
            musicd::ErrorCode::Unsupported, "配置持久化器正在关闭"));
      }
      pending_ = std::move(config);
    }
    cv_.notify_one();
    return musicd::Status::success();
  }

private:
  void run() {
    std::unique_lock<std::mutex> lock(mutex_);
    while (true) {
      cv_.wait(lock, [&] { return stopping_ || pending_ != nullptr; });
      if (stopping_) {
        return;
      }

      auto deadline = std::chrono::steady_clock::now() + debounce_;
      while (!stopping_) {
        if (cv_.wait_until(lock, deadline) == std::cv_status::timeout) {
          break;
        }
        if (stopping_) {
          return;
        }
        deadline = std::chrono::steady_clock::now() + debounce_;
      }
      if (stopping_) {
        return;
      }

      auto config = pending_;
      pending_.reset();
      lock.unlock();
      write_config(path_, *config);
      lock.lock();
    }
  }

  fs::path path_;
  std::chrono::milliseconds debounce_;
  std::mutex mutex_;
  std::condition_variable cv_;
  std::shared_ptr<const Config> pending_;
  bool stopping_{false};
  std::thread worker_;
};

FileConfigPersister::FileConfigPersister(
    std::filesystem::path path, std::chrono::milliseconds debounce)
    : impl_(std::make_shared<Impl>(std::move(path), debounce)) {}

FileConfigPersister::~FileConfigPersister() = default;

musicd::Status FileConfigPersister::save(std::shared_ptr<const Config> config) {
  return impl_->save(std::move(config));
}

} // namespace config
