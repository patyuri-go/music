#ifndef PLUGIN_MEDIA_MEDIA_LIBRARY_MODULE_H
#define PLUGIN_MEDIA_MEDIA_LIBRARY_MODULE_H

#include "media/library_priority.h"
#include "media/registry.h"
#include "plugin/media/lua_library.h"
#include "plugin/plugin_host.h"

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace media_library {
class CacheLibrary;
} // namespace media_library

namespace musicd {
class ITaskPool;
} // namespace musicd

namespace musicd::plugin {

struct MediaImageCacheState;
struct MediaPendingImageOpen;

// 媒体库扩展：向插件注入 host.register_library，并在 setup 成功后把
// 暂存的库注册到 LibraryRegistry。核心 PluginHost 不知道“媒体库”这件事。
class MediaLibraryModule final : public PluginHostModule {
public:
  // priorities / reserved_library_ids 可为空：前者表示不写运行期数字表，
  // 后者表示没有需要保留的配置库 ID。配置库 ID 在注册时直接拒绝。
  explicit MediaLibraryModule(
      std::shared_ptr<media_library::LibraryRegistry> registry,
      std::shared_ptr<media_library::LibraryPriorityTable> priorities = nullptr,
      std::vector<std::string> reserved_library_ids = {},
      std::shared_ptr<media_library::CacheLibrary> cache = nullptr);
  ~MediaLibraryModule() override = default;

  Status install(const PluginModuleContext &ctx) override;
  Status commit(const PluginModuleContext &ctx) override;
  void discard(const PluginModuleContext &ctx) noexcept override;
  void close() noexcept override;

private:
  struct PendingLibrary {
    std::string library_id;
    std::string display_name;
    std::map<std::string, std::int32_t> priorities;
    std::shared_ptr<LuaLibrary> instance;
  };

  struct PluginState {
    std::string plugin_id;
    std::filesystem::path directory;
    std::shared_ptr<PluginExecutor> executor;
    std::vector<PendingLibrary> pending;
    std::shared_ptr<MediaImageCacheState> image_cache;
    bool committed = false;
  };

  void forget_priorities(const PendingLibrary &library) noexcept;

  std::shared_ptr<media_library::LibraryRegistry> registry_;
  std::shared_ptr<media_library::LibraryPriorityTable> priorities_;
  std::unordered_set<std::string> reserved_library_ids_;
  std::shared_ptr<media_library::CacheLibrary> cache_;
  std::shared_ptr<musicd::ITaskPool> image_pool_;
  std::shared_ptr<musicd::ITaskPool> image_byte_pool_;
  std::mutex mutex_;
  std::unordered_map<std::string, std::unique_ptr<PluginState>> states_;
};

} // namespace musicd::plugin

#endif // PLUGIN_MEDIA_MEDIA_LIBRARY_MODULE_H
