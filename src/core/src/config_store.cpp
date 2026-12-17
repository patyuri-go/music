#include "core/config_store.h"

#include <algorithm>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <utility>

namespace config {
namespace {

musicd::Status invalid(std::string message) {
  return musicd::Status::failure(
      musicd::Error::make(musicd::ErrorCode::InvalidRequest, std::move(message)));
}

bool supported_type(const std::string &type) {
  return type == "local" || type == "netease";
}

musicd::Status validate_libraries(const LibrariesConfig &libraries) {
  if (libraries.empty()) {
    return invalid("libraries 至少需要一个库");
  }

  std::unordered_set<std::string> ids;
  std::size_t local_count = 0;
  std::size_t enabled_count = 0;
  std::size_t enabled_netease_count = 0;
  for (std::size_t i = 0; i < libraries.size(); ++i) {
    const auto &library = libraries[i];
    const std::string where = "libraries[" + std::to_string(i) + "]";

    if (library.type.empty()) {
      return invalid(where + ".type 不能为空");
    }
    if (!supported_type(library.type)) {
      return invalid(where + ".type 不受支持: " + library.type);
    }
    if (library.id.empty()) {
      return invalid(where + ".id 不能为空");
    }
    if (library.id.find_first_of(":|=") != std::string::npos) {
      return invalid(where + ".id 不能包含 ':' '|' '=': " + library.id);
    }
    if (!ids.insert(library.id).second) {
      return invalid(where + ".id 重复: " + library.id);
    }
    if (library.display_name.empty()) {
      return invalid(where + ".display_name 不能为空");
    }

    if (library.type == "local") {
      ++local_count;
      if (library.options.index() != 0) {
        return invalid(where + ".options 与 type 不匹配");
      }
      const auto &options = std::get<LocalLibraryConfig>(library.options);
      if (options.metadata_ttl_ms < 0) {
        return invalid(where + ".options.metadata_ttl_ms 不能为负");
      }
      if (options.storage_port < 1 || options.storage_port > 65535) {
        return invalid(where + ".options.storage_port 必须在 1..65535");
      }
      if (options.storage_scheme != "http" &&
          options.storage_scheme != "https") {
        return invalid(where + ".options.storage_scheme 只能是 http 或 https");
      }
      if (options.storage_timeout_ms <= 0) {
        return invalid(where + ".options.storage_timeout_ms 必须大于 0");
      }
    } else {
      if (library.options.index() != 1) {
        return invalid(where + ".options 与 type 不匹配");
      }
      const auto &options = std::get<NeteaseConfig>(library.options);
      if (options.metadata_ttl_ms < 0) {
        return invalid(where + ".options.metadata_ttl_ms 不能为负");
      }
      if (options.timeout_ms <= 0) {
        return invalid(where + ".options.timeout_ms 必须大于 0");
      }
      if (options.max_concurrency < 1) {
        return invalid(where + ".options.max_concurrency 必须至少为 1");
      }
      if (options.min_request_interval_ms < 0) {
        return invalid(where + ".options.min_request_interval_ms 不能为负");
      }
    }

    if (library.enabled) {
      ++enabled_count;
      if (library.type == "netease") {
        ++enabled_netease_count;
        if (library.id != "netease-main") {
          return invalid(where + ".id 启用时必须是 netease-main");
        }
      }
    }
  }

  if (local_count != 1) {
    return invalid("libraries 必须恰好包含一个 local 库");
  }
  if (enabled_count == 0) {
    return invalid("libraries 至少需要一个启用的库");
  }
  if (enabled_netease_count > 1) {
    return invalid("libraries 最多只能启用一个 netease 库");
  }

  return musicd::Status::success();
}

musicd::Status
validate_priority(const LibraryPriorityMap &priorities,
                  const LibrariesConfig &libraries) {
  std::unordered_set<std::string> library_ids;
  for (const auto &library : libraries) {
    library_ids.insert(library.id);
  }

  for (const auto &aspect : priorities) {
    if (!known_library_aspect(aspect.first)) {
      return invalid("library_priority 含未知 aspect: " + aspect.first);
    }
    for (const auto &entry : aspect.second) {
      if (entry.first.empty()) {
        return invalid("library_priority(" + aspect.first +
                       ") 的 library_id 不能为空");
      }
      if (library_ids.count(entry.first) == 0) {
        return invalid("library_priority(" + aspect.first +
                       ") 引用了不存在的库: " + entry.first);
      }
      if (entry.second < 0 || entry.second > kMaxLibraryPriority) {
        return invalid("library_priority(" + aspect.first + ")." +
                       entry.first + " 超出范围 (0-" +
                       std::to_string(kMaxLibraryPriority) + ")");
      }
    }
  }

  return musicd::Status::success();
}

musicd::Status validate_playlist_cache(const PlaylistCacheConfig &config) {
  if (config.playlist_ttl.count() < 0) {
    return invalid("playlist_cache.playlist_ttl 不能为负");
  }
  if (config.track_ttl.count() < 0) {
    return invalid("playlist_cache.track_ttl 不能为负");
  }
  if (config.workers == 0) {
    return invalid("playlist_cache.workers 必须至少为 1");
  }
  if (config.queue_capacity == 0) {
    return invalid("playlist_cache.queue_capacity 必须至少为 1");
  }
  return musicd::Status::success();
}

// 让每个库的 options.id 与 LibraryConfig::id 保持一致，让 netease 的
// options.enabled 跟随 LibraryConfig::enabled，并重建工厂用的 options_json。
void sync_library_options(Config &config) {
  for (auto &library : config.libraries) {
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
}

bool same_netease(const NeteaseConfig &a, const NeteaseConfig &b) {
  return a.id == b.id && a.enabled == b.enabled && a.api_base == b.api_base &&
         a.cookie == b.cookie && a.default_level == b.default_level &&
         a.uid == b.uid && a.timeout_ms == b.timeout_ms &&
         a.metadata_ttl_ms == b.metadata_ttl_ms &&
         a.max_concurrency == b.max_concurrency &&
         a.min_request_interval_ms == b.min_request_interval_ms &&
         a.real_ip == b.real_ip;
}

NeteaseConfig *enabled_netease(Config &config) {
  for (auto &library : config.libraries) {
    if (library.type == "netease" && library.enabled) {
      return &std::get<NeteaseConfig>(library.options);
    }
  }
  return nullptr;
}

const NeteaseConfig *enabled_netease(const Config &config) {
  for (const auto &library : config.libraries) {
    if (library.type == "netease" && library.enabled) {
      return &std::get<NeteaseConfig>(library.options);
    }
  }
  return nullptr;
}

// 删掉优先级里指向已不存在库的 id；裁剪后为空的 aspect 一并删除。
void prune_priority(LibraryPriorityMap &priorities,
                    const LibrariesConfig &libraries) {
  std::unordered_set<std::string> library_ids;
  for (const auto &library : libraries) {
    library_ids.insert(library.id);
  }

  for (auto aspect = priorities.begin(); aspect != priorities.end();) {
    auto &entries = aspect->second;
    for (auto it = entries.begin(); it != entries.end();) {
      if (library_ids.count(it->first) == 0) {
        it = entries.erase(it);
      } else {
        ++it;
      }
    }
    if (entries.empty()) {
      aspect = priorities.erase(aspect);
    } else {
      ++aspect;
    }
  }
}

// 具体实现只在本翻译单元可见。公开头只暴露接口与 ConfigStore 束。
class InMemoryConfigStore final : public IConfigReader,
                                  public IConfigWriter,
                                  public IPlaylistConfig,
                                  public ILibrariesConfig,
                                  public ILibraryPriorityConfig,
                                  public INeteaseConfig {
public:
  InMemoryConfigStore(Config initial,
                      std::shared_ptr<IConfigPersister> persister,
                      ConfigObserver observer);

  std::shared_ptr<const Config> snapshot() const override;
  musicd::Status apply(Config next) override;

  PlaylistCacheConfig playlist_cache() const override;
  musicd::Status apply(const PlaylistCacheConfig &next) override;

  LibrariesConfig libraries() const override;
  musicd::Status apply(const LibrariesConfig &next) override;

  LibraryPriorityMap library_priority() const override;
  musicd::Status apply(const LibraryPriorityMap &next) override;

  musicd::Result<NeteaseConfig> get() const override;
  musicd::Result<bool>
  update(std::function<void(NeteaseConfig &)> mutate) override;
  musicd::Status save() const override;

private:
  void notify(const std::shared_ptr<const Config> &snapshot) const;

  mutable std::mutex mutex_;
  std::shared_ptr<const Config> current_;
  std::shared_ptr<IConfigPersister> persister_;
  ConfigObserver observer_;
};

InMemoryConfigStore::InMemoryConfigStore(
    Config initial, std::shared_ptr<IConfigPersister> persister,
    ConfigObserver observer)
    : persister_(std::move(persister)), observer_(std::move(observer)) {
  auto status = validate_libraries(initial.libraries);
  if (!status.ok()) {
    throw std::invalid_argument(status.error().message);
  }
  status = validate_priority(initial.library_priority, initial.libraries);
  if (!status.ok()) {
    throw std::invalid_argument(status.error().message);
  }
  status = validate_playlist_cache(initial.playlist_cache);
  if (!status.ok()) {
    throw std::invalid_argument(status.error().message);
  }

  sync_library_options(initial);
  current_ = std::make_shared<const Config>(std::move(initial));
}

std::shared_ptr<const Config> InMemoryConfigStore::snapshot() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return current_;
}

musicd::Status InMemoryConfigStore::apply(Config next) {
  auto status = validate_libraries(next.libraries);
  if (!status.ok()) {
    return status;
  }
  status = validate_priority(next.library_priority, next.libraries);
  if (!status.ok()) {
    return status;
  }
  status = validate_playlist_cache(next.playlist_cache);
  if (!status.ok()) {
    return status;
  }

  std::shared_ptr<const Config> snapshot;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    sync_library_options(next);
    current_ = std::make_shared<const Config>(std::move(next));
    snapshot = current_;
  }
  notify(snapshot);
  return musicd::Status::success();
}

PlaylistCacheConfig InMemoryConfigStore::playlist_cache() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return current_->playlist_cache;
}

musicd::Status InMemoryConfigStore::apply(const PlaylistCacheConfig &next) {
  auto status = validate_playlist_cache(next);
  if (!status.ok()) {
    return status;
  }

  std::shared_ptr<const Config> snapshot;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    Config copy = *current_;
    copy.playlist_cache = next;
    current_ = std::make_shared<const Config>(std::move(copy));
    snapshot = current_;
  }
  notify(snapshot);
  return musicd::Status::success();
}

LibrariesConfig InMemoryConfigStore::libraries() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return current_->libraries;
}

musicd::Status InMemoryConfigStore::apply(const LibrariesConfig &next) {
  auto status = validate_libraries(next);
  if (!status.ok()) {
    return status;
  }

  std::shared_ptr<const Config> snapshot;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    Config copy = *current_;
    copy.libraries = next;
    prune_priority(copy.library_priority, copy.libraries);
    sync_library_options(copy);
    current_ = std::make_shared<const Config>(std::move(copy));
    snapshot = current_;
  }
  notify(snapshot);
  return musicd::Status::success();
}

LibraryPriorityMap InMemoryConfigStore::library_priority() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return current_->library_priority;
}

musicd::Status
InMemoryConfigStore::apply(const LibraryPriorityMap &next) {
  std::shared_ptr<const Config> snapshot;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto status = validate_priority(next, current_->libraries);
    if (!status.ok()) {
      return status;
    }
    Config copy = *current_;
    copy.library_priority = next;
    current_ = std::make_shared<const Config>(std::move(copy));
    snapshot = current_;
  }
  notify(snapshot);
  return musicd::Status::success();
}

void InMemoryConfigStore::notify(
    const std::shared_ptr<const Config> &snapshot) const {
  if (observer_ && snapshot != nullptr) {
    observer_(*snapshot);
  }
}

musicd::Result<NeteaseConfig> InMemoryConfigStore::get() const {
  std::lock_guard<std::mutex> lock(mutex_);
  const NeteaseConfig *config = enabled_netease(*current_);
  if (config == nullptr) {
    return musicd::Result<NeteaseConfig>::failure(musicd::Error::make(
        musicd::ErrorCode::NotFound, "没有启用的网易云媒体库"));
  }
  return musicd::Result<NeteaseConfig>::success(*config);
}

musicd::Result<bool>
InMemoryConfigStore::update(std::function<void(NeteaseConfig &)> mutate) {
  if (!mutate) {
    return musicd::Result<bool>::failure(musicd::Error::make(
        musicd::ErrorCode::InvalidRequest, "网易云配置更新回调不能为空"));
  }

  std::shared_ptr<const Config> snapshot;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    Config next = *current_;
    NeteaseConfig *config = enabled_netease(next);
    if (config == nullptr) {
      return musicd::Result<bool>::failure(musicd::Error::make(
          musicd::ErrorCode::NotFound, "没有启用的网易云媒体库"));
    }

    NeteaseConfig before = *config;
    try {
      mutate(*config);
    } catch (const std::exception &error) {
      return musicd::Result<bool>::failure(musicd::Error::make(
          musicd::ErrorCode::Internal,
          std::string("网易云配置更新失败: ") + error.what()));
    } catch (...) {
      return musicd::Result<bool>::failure(musicd::Error::make(
          musicd::ErrorCode::Internal, "网易云配置更新失败"));
    }

    if (config->id != before.id || config->enabled != before.enabled) {
      return musicd::Result<bool>::failure(musicd::Error::make(
          musicd::ErrorCode::InvalidRequest,
          "网易云配置更新不允许修改 id / enabled"));
    }
    if (same_netease(before, *config)) {
      return musicd::Result<bool>::success(false);
    }

    auto status = validate_libraries(next.libraries);
    if (!status.ok()) {
      return musicd::Result<bool>::failure(status.error());
    }
    status = validate_priority(next.library_priority, next.libraries);
    if (!status.ok()) {
      return musicd::Result<bool>::failure(status.error());
    }
    status = validate_playlist_cache(next.playlist_cache);
    if (!status.ok()) {
      return musicd::Result<bool>::failure(status.error());
    }

    sync_library_options(next);
    current_ = std::make_shared<const Config>(std::move(next));
    snapshot = current_;
  }
  notify(snapshot);
  return musicd::Result<bool>::success(true);
}

musicd::Status InMemoryConfigStore::save() const {
  std::shared_ptr<const Config> snapshot;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (enabled_netease(*current_) == nullptr) {
      return musicd::Status::failure(musicd::Error::make(
          musicd::ErrorCode::NotFound, "没有启用的网易云媒体库"));
    }
    if (persister_ == nullptr) {
      return musicd::Status::failure(musicd::Error::make(
          musicd::ErrorCode::Unsupported, "没有配置持久化器"));
    }
    snapshot = current_;
  }
  return persister_->save(std::move(snapshot));
}

} // namespace

ConfigStore make_config_store(Config initial,
                              std::shared_ptr<IConfigPersister> persister,
                              ConfigObserver observer) {
  auto impl = std::make_shared<InMemoryConfigStore>(
      std::move(initial), std::move(persister), std::move(observer));
  return ConfigStore{impl, impl, impl, impl, impl, impl};
}

} // namespace config
