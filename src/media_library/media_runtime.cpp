#include "media_library/media_runtime.h"

#include "media_library/local_library.h"
#include "media_library/playlist_directory.h"
#include "media_library/router.h"

#include <optional>

#include <iostream>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace media_library {
namespace {

struct Runtime {
  std::shared_ptr<CacheLibrary> cache_library;
  std::shared_ptr<LibraryRegistry> registry;
  std::shared_ptr<AspectPriority> aspect_priority;
  std::shared_ptr<EntityLinkResolver> links;
  std::shared_ptr<AggregatePriority> aggregate_priority;
  std::shared_ptr<Router> router;
  std::shared_ptr<MediaRouter> media_router;
  std::shared_ptr<PlaylistDirectory> playlist_directory;
  std::shared_ptr<ArtworkService> artwork;
};

std::mutex &mutex() {
  static std::mutex instance;
  return instance;
}

Runtime &state() {
  static Runtime instance;
  return instance;
}

} // namespace

void initialize_media_runtime_impl(std::vector<LibrarySetup> libraries,
                                   const std::vector<PriorityOrder> &orders,
                                   const CacheLibraryOptions &cache_options) {
  if (libraries.empty()) {
    throw std::invalid_argument(
        "initialize_media_runtime: no library to register");
  }

  Runtime next;
  auto cache = std::make_shared<CacheLibrary>(cache_options);
  std::string cache_error;
  if (!cache->init(cache_error)) {
    // 缓存失败只降级为不缓存：媒体库仍然可用。
    std::cerr << "[cache] disabled: " << cache_error << std::endl;
  } else {
    next.cache_library = std::move(cache);
  }
  next.registry = make_library_registry();

  for (LibrarySetup &setup : libraries) {
    if (setup.library == nullptr) {
      throw std::invalid_argument(
          "initialize_media_runtime: library is null");
    }
    if (setup.options.library_id.empty()) {
      throw std::invalid_argument(
          "initialize_media_runtime: library_id is empty");
    }

    // 共享缓存必须在 HTTP 启动前注入；库构造后、注册前是唯一安全窗口。
    if (auto *aware = dynamic_cast<CacheLibraryAware *>(setup.library.get())) {
      aware->set_cache_library(next.cache_library);
    }

    LibraryRegistration registration;
    registration.library_id = setup.options.library_id;
    registration.display_name = setup.options.display_name.empty()
                                    ? setup.options.library_id
                                    : setup.options.display_name;
    registration.platform = setup.options.platform;
    registration.priority = setup.options.priority;
    registration.enabled = setup.options.enabled;
    registration.limits = setup.options.limits;
    registration.initial_health = setup.options.initial_health;
    registration.initial_health_reason = setup.options.initial_health_reason;

    const std::string library_id = registration.library_id;
    const Status added =
        next.registry->add(std::move(setup.library), registration);
    if (!added.ok()) {
      throw std::runtime_error(
          "initialize_media_runtime: " + library_id + ": " +
          std::string(error_code_name(added.error().code)));
    }
  }

  // 方面优先级：留空即三层回落的内建顺序（本地优先，其次注册项 priority）。
  next.aspect_priority = make_memory_aspect_priority();
  // 内建兜底顺序从注册表现读，避免两处各存一份库清单。
  next.links = make_entity_link_resolver(
      next.aspect_priority, make_registry_builtin_order(next.registry));
  next.aggregate_priority = make_memory_aggregate_priority();
  // 配置里的 library_priority 是优先级唯一出口：每个 aspect 一条顺序。
  // 未注册的 id 只警告不报错：被关闭的库（如 netease.enabled=false）留在
  // 配置里是正常情况。
  for (const PriorityOrder &order : orders) {
    for (const std::string &id : order.library_ids) {
      if (next.registry->library(id) == nullptr) {
        std::cerr << "[media] library_priority(" << order.aspect
                  << ") 引用了未注册的库: " << id << std::endl;
      }
    }
    if (order.aspect == "search") {
      const Status ordered =
          next.aggregate_priority->set_order(order.library_ids);
      if (!ordered.ok()) {
        throw std::runtime_error(
            "initialize_media_runtime: search priority: " +
            std::string(error_code_name(ordered.error().code)) + " " +
            ordered.error().message);
      }
      continue;
    }
    const std::optional<Aspect> aspect = parse_aspect(order.aspect);
    if (!aspect.has_value()) {
      std::cerr << "[media] library_priority.aspect 未知: " << order.aspect
                << std::endl;
      continue;
    }
    const Status ordered =
        next.aspect_priority->set_order(*aspect, order.library_ids);
    if (!ordered.ok()) {
      throw std::runtime_error(
          "initialize_media_runtime: " + order.aspect + " priority: " +
          std::string(error_code_name(ordered.error().code)) + " " +
          ordered.error().message);
    }
  }
  next.router = make_router(next.registry, next.links, next.aspect_priority,
                            next.aggregate_priority);
  next.media_router = make_media_router(next.router);
  next.playlist_directory = make_playlist_directory(next.registry);
  next.artwork = make_artwork_service(next.media_router, next.registry);

  std::lock_guard<std::mutex> lock(mutex());
  state() = std::move(next);
}

void initialize_media_runtime(std::vector<LibrarySetup> libraries,
                              const std::vector<PriorityOrder> &orders) {
  CacheLibraryOptions options;
  options.enabled = false;
  initialize_media_runtime_impl(std::move(libraries), orders, options);
}

void initialize_media_runtime(std::vector<LibrarySetup> libraries,
                              const std::vector<PriorityOrder> &orders,
                              const CacheLibraryOptions &cache_options) {
  initialize_media_runtime_impl(std::move(libraries), orders, cache_options);
}

bool media_runtime_initialized() noexcept {
  std::lock_guard<std::mutex> lock(mutex());
  return state().media_router != nullptr;
}

std::shared_ptr<CacheLibrary> cache_library_ptr() noexcept {
  std::lock_guard<std::mutex> lock(mutex());
  return state().cache_library;
}

std::shared_ptr<MediaRouter> media_router_ptr() noexcept {
  std::lock_guard<std::mutex> lock(mutex());
  return state().media_router;
}

std::shared_ptr<PlaylistDirectory> playlist_directory_ptr() noexcept {
  std::lock_guard<std::mutex> lock(mutex());
  return state().playlist_directory;
}

std::shared_ptr<LibraryRegistry> library_registry_ptr() noexcept {
  std::lock_guard<std::mutex> lock(mutex());
  return state().registry;
}

std::shared_ptr<EntityLinkResolver> entity_links_ptr() noexcept {
  std::lock_guard<std::mutex> lock(mutex());
  return state().links;
}

std::shared_ptr<ArtworkService> artwork_service_ptr() noexcept {
  std::lock_guard<std::mutex> lock(mutex());
  return state().artwork;
}

MediaRouter &media_router() {
  std::lock_guard<std::mutex> lock(mutex());
  if (state().media_router == nullptr) {
    throw std::runtime_error("media_runtime 未初始化");
  }
  return *state().media_router;
}

PlaylistDirectory &playlist_directory() {
  std::lock_guard<std::mutex> lock(mutex());
  if (state().playlist_directory == nullptr) {
    throw std::runtime_error("media_runtime 未初始化");
  }
  return *state().playlist_directory;
}

LibraryRegistry &library_registry() {
  std::lock_guard<std::mutex> lock(mutex());
  if (state().registry == nullptr) {
    throw std::runtime_error("media_runtime 未初始化");
  }
  return *state().registry;
}

EntityLinkResolver &entity_links() {
  std::lock_guard<std::mutex> lock(mutex());
  if (state().links == nullptr) {
    throw std::runtime_error("media_runtime 未初始化");
  }
  return *state().links;
}

ArtworkService &artwork_service() {
  std::lock_guard<std::mutex> lock(mutex());
  if (state().artwork == nullptr) {
    throw std::runtime_error("media_runtime 未初始化");
  }
  return *state().artwork;
}

namespace {

// TODO(N6): 跨库聚合完成后删除这些兼容访问器。
std::shared_ptr<LocalLibrary> local_library_impl() {
  std::shared_ptr<LibraryRegistry> registry = library_registry_ptr();
  if (registry == nullptr) {
    return nullptr;
  }
  for (const LibraryRegistration &entry : registry->list()) {
    if (entry.platform != PlatformKind::Local) {
      continue;
    }
    std::shared_ptr<Library> library = registry->library(entry.library_id);
    if (auto local = std::dynamic_pointer_cast<LocalLibrary>(library)) {
      return local;
    }
  }
  return nullptr;
}

} // namespace

std::optional<SourceRef> compat_ref_for(EntityType type, int internal_id) {
  std::shared_ptr<LocalLibrary> local = local_library_impl();
  if (local == nullptr) {
    return std::nullopt;
  }
  return local->ref_for_compat(type, internal_id);
}

std::optional<int> compat_internal_id_of(const SourceRef &ref) {
  std::shared_ptr<LocalLibrary> local = local_library_impl();
  if (local == nullptr) {
    return std::nullopt;
  }
  return local->internal_id_of(ref);
}

std::optional<std::string> compat_entity_id(EntityType type,
                                         int internal_id) {
  std::shared_ptr<LocalLibrary> local = local_library_impl();
  if (local == nullptr) {
    return std::nullopt;
  }
  return local->entity_id_of(type, internal_id);
}

std::optional<std::string> compat_artwork_entity_id(const SourceRef &owner) {
  std::shared_ptr<LocalLibrary> local = local_library_impl();
  if (local == nullptr) {
    return std::nullopt;
  }
  return local->artwork_entity_id(owner);
}

std::optional<TrackTransport> compat_track_transport(int internal_id) {
  std::shared_ptr<LocalLibrary> local = local_library_impl();
  if (local == nullptr) {
    return std::nullopt;
  }
  return local->track_transport(internal_id);
}

bool compat_snapshot(CatalogSnapshot &out) {
  std::shared_ptr<LocalLibrary> local = local_library_impl();
  if (local == nullptr) {
    return false;
  }
  out = local->snapshot();
  return true;
}

void shutdown_media_runtime() noexcept {
  Runtime previous;
  {
    std::lock_guard<std::mutex> lock(mutex());
    previous = std::move(state());
    state() = Runtime{};
  }
  // 关闭动作放在锁外：close() 可能阻塞，也可能回调注册表。
  if (previous.registry != nullptr) {
    previous.registry->shutdown();
  }
  if (previous.cache_library != nullptr) {
    previous.cache_library->shutdown();
  }
}

} // namespace media_library
