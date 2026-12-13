#include "runtime/media_runtime.h"

#include "cache/metadata_cache.h"
#include "core/json_util.h"
#include "core/task_pool.h"
#include "playlist/playlist.h"
#include "providers/local/local_library.h"
#include "providers/netease/netease_library.h"
#include "routing/playlist_directory.h"
#include "routing/router.h"

#include <chrono>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <unordered_set>
#include <utility>

namespace media_library {

// 运行期状态。MediaRuntime 持有它，进程内只允许一份：HTTP 层通过下面的
// 访问器读取，Jellyfin 兼容层因此与主服务共用同一套库实例。
struct RuntimeState {
  std::shared_ptr<CacheLibrary> cache_library;
  std::shared_ptr<musicd::ITaskPool> metadata_validator_pool;
  std::shared_ptr<IMetadataCache> metadata_cache;
  std::shared_ptr<LibraryRegistry> registry;
  std::shared_ptr<AspectPriority> aspect_priority;
  std::shared_ptr<EntityLinkResolver> links;
  std::shared_ptr<AggregatePriority> aggregate_priority;
  std::shared_ptr<Router> router;
  std::shared_ptr<MediaRouter> media_router;
  std::shared_ptr<IPlaylistDirectory> playlist_directory;
  std::shared_ptr<ArtworkService> artwork;
};

namespace {

std::mutex &mutex() {
  static std::mutex instance;
  return instance;
}

std::shared_ptr<RuntimeState> &runtime_state() {
  static std::shared_ptr<RuntimeState> instance;
  return instance;
}

// —— 工厂实现 ——
//
// 放在 media_runtime.cpp：组合根是唯一需要知道「配置块 → 具体库」映射的地方，
// 注册表与路由层都不引入具体库头。

Result<std::shared_ptr<Library>>
create_local_library(const LibrarySpec &spec,
                     std::shared_ptr<IMetadataCache> metadata_cache,
                     std::shared_ptr<storage::IStorageReader> storage) {
  // 空 options_json 兼容手工构造的 LibrarySpec；一旦提供就必须是合法对象。
  int metadata_ttl_ms = 600000;
  if (!spec.options_json.empty()) {
    const auto parsed = json_util::parse(spec.options_json);
    if (!parsed.has_value() || !parsed->isObject()) {
      return Result<std::shared_ptr<Library>>::failure(Error::make(
          ErrorCode::InvalidRequest, "local options_json is not a JSON object"));
    }
    metadata_ttl_ms = static_cast<int>(
        json_util::int_or(*parsed, "metadata_ttl_ms", metadata_ttl_ms));
  }
  if (metadata_ttl_ms < 0) {
    return Result<std::shared_ptr<Library>>::failure(Error::make(
        ErrorCode::InvalidRequest,
        "local metadata_ttl_ms must be non-negative"));
  }

  try {
    auto library = std::make_shared<LocalLibrary>(
        spec.library_id, spec.display_name, /*cache=*/nullptr,
        std::move(metadata_cache),
        std::chrono::milliseconds{metadata_ttl_ms}, std::move(storage));
    library->initialize();
    return Result<std::shared_ptr<Library>>::success(std::move(library));
  } catch (const std::exception &e) {
    return Result<std::shared_ptr<Library>>::failure(
        Error::make(ErrorCode::ProviderUnavailable,
                    std::string("local library: ") + e.what()));
  }
}

Result<std::shared_ptr<Library>>
create_netease_library(
    const LibrarySpec &spec, std::shared_ptr<IMetadataCache> metadata_cache,
    std::shared_ptr<config::INeteaseConfig> netease_config) {
  const auto parsed = json_util::parse(spec.options_json);
  if (!parsed.has_value() || !parsed->isObject()) {
    return Result<std::shared_ptr<Library>>::failure(Error::make(
        ErrorCode::InvalidRequest, "netease options_json is not a JSON object"));
  }
  const Json::Value &options = *parsed;

  api_enhanced::NeteaseTransportOptions transport;
  transport.api_base = json_util::string_or(
      options, "api_base", transport.api_base);
  transport.cookie = json_util::string_or(options, "cookie", {});
  transport.timeout_ms = static_cast<int>(
      json_util::int_or(options, "timeout_ms", transport.timeout_ms));
  transport.max_concurrency = static_cast<int>(json_util::int_or(
      options, "max_concurrency", transport.max_concurrency));
  transport.min_request_interval_ms = static_cast<int>(json_util::int_or(
      options, "min_request_interval_ms",
      transport.min_request_interval_ms));
  transport.real_ip = json_util::string_or(options, "real_ip", {});

  api_enhanced::NeteaseClientOptions client;
  client.netease_config = std::move(netease_config);
  client.cookie = json_util::string_or(options, "cookie", {});
  client.real_ip = json_util::string_or(options, "real_ip", {});
  client.default_level = json_util::string_or(
      options, "default_level", client.default_level);
  client.metadata_ttl_ms = static_cast<int>(
      json_util::int_or(options, "metadata_ttl_ms", client.metadata_ttl_ms));

  const std::string uid = json_util::string_or(options, "uid", {});
  auto created = make_netease_library(
      spec.library_id, spec.display_name, transport, client, uid,
      /*cache=*/nullptr, /*http=*/nullptr, std::move(metadata_cache));
  if (!created.ok()) {
    return Result<std::shared_ptr<Library>>::failure(created.error());
  }
  return Result<std::shared_ptr<Library>>::success(created.value());
}

} // namespace

Result<MediaRuntimeOptions> build_media_runtime_options(
    const config::LibrariesConfig &libraries,
    const std::vector<config::LibraryPriorityConfig> &priority,
    const CacheLibraryOptions &cache) {
  auto invalid = [](const std::string &message) {
    return Result<MediaRuntimeOptions>::failure(
        Error::make(ErrorCode::InvalidRequest, message));
  };

  if (libraries.empty()) {
    return invalid("libraries 不能为空");
  }

  MediaRuntimeOptions options;
  options.cache = cache;

  std::size_t local_count = 0;
  std::size_t enabled_count = 0;
  std::size_t enabled_netease_count = 0;
  std::unordered_set<std::string> enabled_ids;

  for (std::size_t i = 0; i < libraries.size(); ++i) {
    const config::LibraryConfig &library = libraries[i];
    const std::string where = "libraries[" + std::to_string(i) + "]";

    if (library.id.empty()) {
      return invalid(where + ".id 不能为空");
    }
    if (library.display_name.empty()) {
      return invalid(where + ".display_name 不能为空");
    }

    if (library.type == "local") {
      ++local_count;
    }

    if (!library.enabled) {
      continue;
    }

    ++enabled_count;
    enabled_ids.insert(library.id);

    LibrarySetup setup;
    setup.spec.library_id = library.id;
    setup.spec.display_name = library.display_name;
    setup.enabled = true;

    if (library.type == "local") {
      const auto *local =
          std::get_if<config::LocalLibraryConfig>(&library.options);
      if (local == nullptr) {
        return invalid(where + ".options 与 type 不匹配");
      }
      setup.spec.platform = PlatformKind::Local;
      setup.spec.options_json = local->options_json;
      setup.spec.priority = library.priority == 0 ? 100 : library.priority;
    } else if (library.type == "netease") {
      const auto *netease =
          std::get_if<config::NeteaseConfig>(&library.options);
      if (netease == nullptr) {
        return invalid(where + ".options 与 type 不匹配");
      }
      if (library.id != "netease-main") {
        return invalid(where +
                       ": 启用的网易云库 id 必须是 netease-main");
      }
      ++enabled_netease_count;
      setup.spec.platform = PlatformKind::NetEase;
      setup.spec.options_json = netease->options_json;
      setup.spec.priority = library.priority == 0 ? 50 : library.priority;
      setup.limits.max_concurrency = netease->max_concurrency;
      setup.limits.default_timeout_ms = netease->timeout_ms;
    } else {
      return invalid(where + ".type 不支持: " + library.type);
    }

    options.libraries.push_back(std::move(setup));
  }

  if (local_count != 1) {
    return invalid("libraries 必须恰好包含一个 local 库");
  }
  if (enabled_count == 0) {
    return invalid("至少需要一个启用的媒体库");
  }
  if (enabled_netease_count > 1) {
    return invalid("最多只能启用一个网易云库");
  }

  for (const config::LibraryPriorityConfig &entry : priority) {
    if (entry.aspect.empty()) {
      return invalid("library_priority.aspect 不能为空");
    }

    PriorityOrder order;
    order.aspect = entry.aspect;
    for (const std::string &id : entry.library_ids) {
      if (enabled_ids.find(id) != enabled_ids.end()) {
        order.library_ids.push_back(id);
      }
    }
    // 全部引用都被禁用时保留内建顺序，不写入空顺序。
    if (!order.library_ids.empty()) {
      options.orders.push_back(std::move(order));
    }
  }

  return Result<MediaRuntimeOptions>::success(std::move(options));
}

MediaRuntime::MediaRuntime(const MediaRuntimeOptions &options) {
  if (options.libraries.empty()) {
    throw std::invalid_argument("MediaRuntime: no library to register");
  }
  {
    std::lock_guard<std::mutex> lock(mutex());
    if (runtime_state() != nullptr) {
      throw std::runtime_error("MediaRuntime 已经初始化");
    }
  }

  auto next = std::make_shared<RuntimeState>();
  auto cache = std::make_shared<CacheLibrary>(options.cache);
  std::string cache_error;
  if (!cache->init(cache_error)) {
    // 缓存失败只降级为不缓存：媒体库仍然可用。
    std::cerr << "[cache] disabled: " << cache_error << std::endl;
  } else {
    next->cache_library = std::move(cache);
  }

  next->metadata_validator_pool = musicd::make_task_pool(
      musicd::TaskPoolOptions{/*workers=*/2, /*queue_capacity=*/256,
                              /*default_work_timeout=*/std::nullopt});
  next->metadata_cache =
      make_metadata_cache(next->metadata_validator_pool);
  if (next->metadata_cache == nullptr) {
    throw std::runtime_error("MediaRuntime: metadata cache is not configured");
  }

  next->registry = make_library_registry();

  const std::shared_ptr<IMetadataCache> metadata_cache = next->metadata_cache;
  const std::shared_ptr<config::INeteaseConfig> netease_config =
      options.netease_config;
  const std::shared_ptr<storage::IStorageReader> storage = options.storage;
  const std::map<PlatformKind, LibraryFactory> factories = {
      {PlatformKind::Local,
       [metadata_cache, storage](const LibrarySpec &spec) {
         return create_local_library(spec, metadata_cache, storage);
       }},
      {PlatformKind::NetEase,
       [metadata_cache, netease_config](const LibrarySpec &spec) {
         return create_netease_library(spec, metadata_cache, netease_config);
       }},
  };

  try {
    for (const LibrarySetup &setup : options.libraries) {
      const LibrarySpec &spec = setup.spec;
      if (spec.library_id.empty()) {
        throw std::invalid_argument("MediaRuntime: library_id is empty");
      }

      const auto factory = factories.find(spec.platform);
      if (factory == factories.end()) {
        throw std::runtime_error(
            "MediaRuntime: " + spec.library_id + ": no factory for platform " +
            std::string(platform_kind_name(spec.platform)));
      }
      Result<std::shared_ptr<Library>> created = factory->second(spec);
      if (!created.ok()) {
        throw std::runtime_error(
            "MediaRuntime: " + spec.library_id + ": " +
            std::string(error_code_name(created.error().code)) + " " +
            created.error().message);
      }
      std::shared_ptr<Library> library = std::move(created).value();
      if (library == nullptr) {
        throw std::runtime_error("MediaRuntime: " + spec.library_id +
                                 ": factory returned null");
      }

      // 共享缓存必须在 HTTP 启动前注入；库构造后、注册前是唯一安全窗口。
      if (auto *aware = dynamic_cast<CacheLibraryAware *>(library.get())) {
        aware->set_cache_library(next->cache_library);
      }

      LibraryRegistration registration;
      registration.library_id = spec.library_id;
      registration.display_name =
          spec.display_name.empty() ? spec.library_id : spec.display_name;
      registration.platform = spec.platform;
      registration.priority = spec.priority;
      registration.enabled = setup.enabled;
      registration.limits = setup.limits;
      registration.initial_health = setup.initial_health;
      registration.initial_health_reason = setup.initial_health_reason;

      // 网易云工厂在创建时已完成登录探测；注册初始健康必须用探测结果，
      // 否则未登录的库会先按 Ok 被路由到一次注定失败的请求上。
      if (auto *netease = dynamic_cast<NeteaseLibrary *>(library.get())) {
        const HealthSnapshot health = netease->health();
        registration.initial_health = health.state;
        registration.initial_health_reason = health.reason;
      }

      const std::string library_id = registration.library_id;
      const Status added =
          next->registry->add(std::move(library), registration);
      if (!added.ok()) {
        // 重复 library_id 在这里是 fatal：配置错误不能静默覆盖。
        throw std::runtime_error(
            "MediaRuntime: " + library_id + ": " +
            std::string(error_code_name(added.error().code)) + " " +
            added.error().message);
      }
    }

    // 方面优先级：留空即三层回落的内建顺序（本地优先，其次注册项 priority）。
    next->aspect_priority = make_memory_aspect_priority();
    // 内建兜底顺序从注册表现读，避免两处各存一份库清单。
    next->links = make_entity_link_resolver(
        next->aspect_priority, make_registry_builtin_order(next->registry));
    next->aggregate_priority = make_memory_aggregate_priority();
    // 配置里的 library_priority 是优先级唯一出口：每个 aspect 一条顺序。
    // 未注册的 id 只警告不报错：被关闭的库（如 netease.enabled=false）留在
    // 配置里是正常情况。
    for (const PriorityOrder &order : options.orders) {
      for (const std::string &id : order.library_ids) {
        if (next->registry->library(id) == nullptr) {
          std::cerr << "[media] library_priority(" << order.aspect
                    << ") 引用了未注册的库: " << id << std::endl;
        }
      }
      if (order.aspect == "search") {
        const Status ordered =
            next->aggregate_priority->set_order(order.library_ids);
        if (!ordered.ok()) {
          throw std::runtime_error(
              "MediaRuntime: search priority: " +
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
          next->aspect_priority->set_order(*aspect, order.library_ids);
      if (!ordered.ok()) {
        throw std::runtime_error(
            "MediaRuntime: " + order.aspect + " priority: " +
            std::string(error_code_name(ordered.error().code)) + " " +
            ordered.error().message);
      }
    }
    next->router = make_router(next->registry, next->links,
                               next->aspect_priority, next->aggregate_priority);
    next->media_router = make_media_router(next->router);
    auto playlist_store = playlist::make_json_playlist_store();
    playlist_store->load();
    next->playlist_directory = make_playlist_directory(
        next->registry, std::move(playlist_store), next->media_router);
    next->artwork = make_artwork_service(next->media_router, next->registry);
  } catch (...) {
    // 构造中途失败时不能让已经注册的库泄漏；注册表逆序 close 后释放缓存。
    if (next->registry != nullptr) {
      next->registry->shutdown();
    }
    if (next->metadata_validator_pool != nullptr) {
      next->metadata_validator_pool->stop();
    }
    if (next->cache_library != nullptr) {
      next->cache_library->shutdown();
    }
    throw;
  }

  {
    std::lock_guard<std::mutex> lock(mutex());
    runtime_state() = next;
  }
  state_ = std::move(next);
}

MediaRuntime::~MediaRuntime() {
  std::shared_ptr<RuntimeState> previous;
  {
    std::lock_guard<std::mutex> lock(mutex());
    if (runtime_state() == state_) {
      previous = std::move(runtime_state());
      runtime_state().reset();
    }
  }
  if (previous == nullptr) {
    return;
  }
  // 注册表 shutdown 自带「按注册逆序 remove + close」语义；这里不再重复
  // remove，否则同一个 Library 会被 close 两次。
  if (previous->registry != nullptr) {
    previous->registry->shutdown();
  }
  if (previous->metadata_validator_pool != nullptr) {
    previous->metadata_validator_pool->stop();
  }
  if (previous->cache_library != nullptr) {
    previous->cache_library->shutdown();
  }
}

bool media_runtime_initialized() noexcept {
  std::lock_guard<std::mutex> lock(mutex());
  return runtime_state() != nullptr && runtime_state()->media_router != nullptr;
}

std::shared_ptr<CacheLibrary> cache_library_ptr() noexcept {
  std::lock_guard<std::mutex> lock(mutex());
  return runtime_state() == nullptr ? nullptr : runtime_state()->cache_library;
}

std::shared_ptr<MediaRouter> media_router_ptr() noexcept {
  std::lock_guard<std::mutex> lock(mutex());
  return runtime_state() == nullptr ? nullptr : runtime_state()->media_router;
}

std::shared_ptr<IPlaylistDirectory> playlist_directory_ptr() noexcept {
  std::lock_guard<std::mutex> lock(mutex());
  return runtime_state() == nullptr ? nullptr
                                    : runtime_state()->playlist_directory;
}

std::shared_ptr<LibraryRegistry> library_registry_ptr() noexcept {
  std::lock_guard<std::mutex> lock(mutex());
  return runtime_state() == nullptr ? nullptr : runtime_state()->registry;
}

std::shared_ptr<EntityLinkResolver> entity_links_ptr() noexcept {
  std::lock_guard<std::mutex> lock(mutex());
  return runtime_state() == nullptr ? nullptr : runtime_state()->links;
}

std::shared_ptr<ArtworkService> artwork_service_ptr() noexcept {
  std::lock_guard<std::mutex> lock(mutex());
  return runtime_state() == nullptr ? nullptr : runtime_state()->artwork;
}

MediaRouter &media_router() {
  std::lock_guard<std::mutex> lock(mutex());
  if (runtime_state() == nullptr || runtime_state()->media_router == nullptr) {
    throw std::runtime_error("media_runtime 未初始化");
  }
  return *runtime_state()->media_router;
}

IPlaylistDirectory &playlist_directory() {
  std::lock_guard<std::mutex> lock(mutex());
  if (runtime_state() == nullptr ||
      runtime_state()->playlist_directory == nullptr) {
    throw std::runtime_error("media_runtime 未初始化");
  }
  return *runtime_state()->playlist_directory;
}

LibraryRegistry &library_registry() {
  std::lock_guard<std::mutex> lock(mutex());
  if (runtime_state() == nullptr || runtime_state()->registry == nullptr) {
    throw std::runtime_error("media_runtime 未初始化");
  }
  return *runtime_state()->registry;
}

EntityLinkResolver &entity_links() {
  std::lock_guard<std::mutex> lock(mutex());
  if (runtime_state() == nullptr || runtime_state()->links == nullptr) {
    throw std::runtime_error("media_runtime 未初始化");
  }
  return *runtime_state()->links;
}

ArtworkService &artwork_service() {
  std::lock_guard<std::mutex> lock(mutex());
  if (runtime_state() == nullptr || runtime_state()->artwork == nullptr) {
    throw std::runtime_error("media_runtime 未初始化");
  }
  return *runtime_state()->artwork;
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

} // namespace media_library