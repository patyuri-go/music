#include "routing/library_order.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <unordered_map>
#include <utility>

namespace media_library {
namespace {

class RegistryBuiltinOrder final : public BuiltinOrderSource {
public:
  explicit RegistryBuiltinOrder(std::shared_ptr<LibraryRegistry> registry)
      : registry_(std::move(registry)) {}

  std::vector<std::string> order() const override {
    if (registry_ == nullptr) {
      return {};
    }
    return registry_->fallback_order();
  }

private:
  std::shared_ptr<LibraryRegistry> registry_;
};

} // namespace

std::shared_ptr<BuiltinOrderSource>
make_registry_builtin_order(std::shared_ptr<LibraryRegistry> registry) {
  return std::make_shared<RegistryBuiltinOrder>(std::move(registry));
}

LibraryOrderResolver::LibraryOrderResolver(
    std::shared_ptr<LibraryRegistry> registry,
    std::shared_ptr<LibraryPriorityTable> priorities,
    std::shared_ptr<BuiltinOrderSource> builtin)
    : registry_(std::move(registry)), priorities_(std::move(priorities)),
      builtin_(std::move(builtin)) {
  if (builtin_ == nullptr && registry_ != nullptr) {
    builtin_ = make_registry_builtin_order(registry_);
  }
}

std::vector<std::string> LibraryOrderResolver::fallback_order() const {
  if (builtin_ != nullptr) {
    return builtin_->order();
  }
  if (registry_ != nullptr) {
    return registry_->fallback_order();
  }
  return {};
}

LibraryPriorityTable::AspectMap
LibraryOrderResolver::numbers_of(std::string_view aspect) const {
  if (priorities_ == nullptr) {
    return {};
  }
  return priorities_->numbers(std::string(aspect));
}

std::vector<std::string>
LibraryOrderResolver::order(std::string_view aspect) const {
  const std::vector<std::string> fallback = fallback_order();
  const LibraryPriorityTable::AspectMap numbers = numbers_of(aspect);

  std::vector<std::pair<std::int32_t, std::size_t>> numbered;
  std::vector<std::string> unset;
  numbered.reserve(fallback.size());
  unset.reserve(fallback.size());
  for (std::size_t i = 0; i < fallback.size(); ++i) {
    const auto it = numbers.find(fallback[i]);
    if (it != numbers.end()) {
      numbered.emplace_back(it->second, i);
      continue;
    }
    unset.push_back(fallback[i]);
  }

  std::stable_sort(numbered.begin(), numbered.end(),
                   [](const auto &a, const auto &b) {
                     if (a.first != b.first) {
                       return a.first < b.first;
                     }
                     return a.second < b.second;
                   });

  std::vector<std::string> result;
  result.reserve(fallback.size());
  for (const auto &entry : numbered) {
    result.push_back(fallback[entry.second]);
  }
  for (const std::string &library_id : unset) {
    result.push_back(library_id);
  }
  return result;
}

std::vector<std::string> LibraryOrderResolver::order(Aspect aspect) const {
  return order(aspect_name(aspect));
}

std::vector<std::vector<std::string>>
LibraryOrderResolver::search_tiers() const {
  const std::vector<std::string> fallback = fallback_order();
  const LibraryPriorityTable::AspectMap numbers = numbers_of("search");

  std::map<std::int32_t, std::vector<std::string>> groups;
  std::vector<std::string> unset;
  unset.reserve(fallback.size());
  for (const std::string &library_id : fallback) {
    const auto it = numbers.find(library_id);
    if (it != numbers.end()) {
      groups[it->second].push_back(library_id);
      continue;
    }
    unset.push_back(library_id);
  }

  std::vector<std::vector<std::string>> tiers;
  tiers.reserve(groups.size() + unset.size());
  for (auto &group : groups) {
    tiers.push_back(std::move(group.second));
  }
  for (const std::string &library_id : unset) {
    tiers.push_back({library_id});
  }
  return tiers;
}

std::shared_ptr<LibraryOrderResolver>
make_library_order_resolver(std::shared_ptr<LibraryRegistry> registry,
                            std::shared_ptr<LibraryPriorityTable> priorities) {
  auto builtin = make_registry_builtin_order(registry);
  return std::make_shared<LibraryOrderResolver>(
      std::move(registry), std::move(priorities), std::move(builtin));
}

} // namespace media_library
