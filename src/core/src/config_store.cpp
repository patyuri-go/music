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

LibrariesConfig
filter_libraries(const LibrariesConfig &libraries,
                 std::unordered_set<std::string> &ignored_ids) {
  LibrariesConfig filtered;
  filtered.reserve(libraries.size());
  for (const auto &library : libraries) {
    if (library.type.empty() || library.type == "local") {
      filtered.push_back(library);
    } else if (!library.id.empty()) {
      ignored_ids.insert(library.id);
    }
  }
  return filtered;
}

musicd::Status validate_libraries(const LibrariesConfig &libraries) {
  if (libraries.empty()) {
    return invalid("libraries 至少需要一个库");
  }

  std::unordered_set<std::string> ids;
  std::size_t local_count = 0;
  std::size_t enabled_count = 0;
  for (std::size_t i = 0; i < libraries.size(); ++i) {
    const auto &library = libraries[i];
    const std::string where = "libraries[" + std::to_string(i) + "]";

    if (library.type.empty()) {
      return invalid(where + ".type 不能为空");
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

    ++local_count;
    const auto &options = library.options;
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

    if (library.enabled) {
      ++enabled_count;
    }
  }

  if (local_count != 1) {
    return invalid("libraries 必须恰好包含一个 local 库");
  }
  if (enabled_count == 0) {
    return invalid("libraries 至少需要一个启用的库");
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

// 让每个库的 options.id 与 LibraryConfig::id 保持一致，并重建工厂用的
// options_json。
void sync_library_options(Config &config) {
  for (auto &library : config.libraries) {
    auto &options = library.options;
    options.id = library.id;
    options.options_json = library_options_json(library);
  }
}

// 删掉优先级里属于被忽略库（ids_to_remove）的条目；仅当某个 aspect 因此
// 被清空时删除该 aspect，显式空 aspect 保留。其他悬空引用交给校验拒绝。
void prune_priority(LibraryPriorityMap &priorities,
                    const std::unordered_set<std::string> &ids_to_remove) {
  if (ids_to_remove.empty()) {
    return;
  }
  for (auto aspect = priorities.begin(); aspect != priorities.end();) {
    auto &entries = aspect->second;
    bool removed = false;
    for (auto it = entries.begin(); it != entries.end();) {
      if (ids_to_remove.count(it->first) != 0) {
        it = entries.erase(it);
        removed = true;
      } else {
        ++it;
      }
    }
    if (removed && entries.empty()) {
      aspect = priorities.erase(aspect);
    } else {
      ++aspect;
    }
  }
}

// 节级替换 libraries 时，删除所有不再存在于库集合中的优先级条目；仅当
// 某个 aspect 因此被清空时删除该 aspect。
void prune_dangling_priority(LibraryPriorityMap &priorities,
                             const LibrariesConfig &libraries) {
  std::unordered_set<std::string> library_ids;
  for (const auto &library : libraries) {
    library_ids.insert(library.id);
  }
  for (auto aspect = priorities.begin(); aspect != priorities.end();) {
    auto &entries = aspect->second;
    bool removed = false;
    for (auto it = entries.begin(); it != entries.end();) {
      if (library_ids.count(it->first) == 0) {
        it = entries.erase(it);
        removed = true;
      } else {
        ++it;
      }
    }
    if (removed && entries.empty()) {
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
                                  public ILibraryPriorityConfig {
public:
  InMemoryConfigStore(Config initial, ConfigObserver observer);

  std::shared_ptr<const Config> snapshot() const override;
  musicd::Status apply(Config next) override;

  PlaylistCacheConfig playlist_cache() const override;
  musicd::Status apply(const PlaylistCacheConfig &next) override;

  LibrariesConfig libraries() const override;
  musicd::Status apply(const LibrariesConfig &next) override;

  LibraryPriorityMap library_priority() const override;
  musicd::Status apply(const LibraryPriorityMap &next) override;

private:
  void notify(const std::shared_ptr<const Config> &snapshot) const;

  mutable std::mutex mutex_;
  std::shared_ptr<const Config> current_;
  ConfigObserver observer_;
};

InMemoryConfigStore::InMemoryConfigStore(Config initial,
                                         ConfigObserver observer)
    : observer_(std::move(observer)) {
  std::unordered_set<std::string> ignored_ids;
  initial.libraries = filter_libraries(initial.libraries, ignored_ids);
  prune_priority(initial.library_priority, ignored_ids);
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
  std::unordered_set<std::string> ignored_ids;
  next.libraries = filter_libraries(next.libraries, ignored_ids);
  prune_priority(next.library_priority, ignored_ids);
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
  std::unordered_set<std::string> ignored_ids;
  LibrariesConfig filtered = filter_libraries(next, ignored_ids);
  auto status = validate_libraries(filtered);
  if (!status.ok()) {
    return status;
  }

  std::shared_ptr<const Config> snapshot;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    Config copy = *current_;
    copy.libraries = std::move(filtered);
    prune_dangling_priority(copy.library_priority, copy.libraries);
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

} // namespace

ConfigStore make_config_store(Config initial,
                              std::shared_ptr<IConfigPersister> persister,
                              ConfigObserver observer) {
  (void)persister;
  auto impl =
      std::make_shared<InMemoryConfigStore>(std::move(initial),
                                            std::move(observer));
  return ConfigStore{impl, impl, impl, impl, impl};
}

} // namespace config
