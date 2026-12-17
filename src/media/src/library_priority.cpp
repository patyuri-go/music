#include "media/library_priority.h"

#include <mutex>
#include <utility>

namespace media_library {

void LibraryPriorityTable::replace_config(const Snapshot &next) {
  std::unique_lock lock(mutex_);
  config_ = next;
}

void LibraryPriorityTable::set_plugin(const std::string &aspect,
                                      const std::string &library_id,
                                      std::int32_t value) {
  std::unique_lock lock(mutex_);
  plugin_[aspect][library_id] = value;
}

void LibraryPriorityTable::remove_plugin(const std::string &library_id) {
  std::unique_lock lock(mutex_);
  for (auto it = plugin_.begin(); it != plugin_.end();) {
    it->second.erase(library_id);
    if (it->second.empty()) {
      it = plugin_.erase(it);
    } else {
      ++it;
    }
  }
}

LibraryPriorityTable::AspectMap
LibraryPriorityTable::numbers(const std::string &aspect) const {
  std::shared_lock lock(mutex_);
  AspectMap merged;
  const auto config_it = config_.find(aspect);
  if (config_it != config_.end()) {
    merged = config_it->second;
  }
  const auto plugin_it = plugin_.find(aspect);
  if (plugin_it != plugin_.end()) {
    for (const auto &entry : plugin_it->second) {
      merged[entry.first] = entry.second;
    }
  }
  return merged;
}

std::optional<std::int32_t>
LibraryPriorityTable::value(const std::string &aspect,
                            const std::string &library_id) const {
  const AspectMap merged = numbers(aspect);
  const auto it = merged.find(library_id);
  if (it == merged.end()) {
    return std::nullopt;
  }
  return it->second;
}

} // namespace media_library
