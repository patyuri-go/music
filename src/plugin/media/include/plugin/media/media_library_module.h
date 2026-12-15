#ifndef PLUGIN_MEDIA_MEDIA_LIBRARY_MODULE_H
#define PLUGIN_MEDIA_MEDIA_LIBRARY_MODULE_H

#include "media/registry.h"
#include "plugin/media/lua_library.h"
#include "plugin/plugin_host.h"

#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace musicd::plugin {

// 媒体库扩展：向插件注入 host.register_library，并在 setup 成功后把
// 暂存的库注册到 LibraryRegistry。核心 PluginHost 不知道“媒体库”这件事。
class MediaLibraryModule final : public PluginHostModule {
public:
  explicit MediaLibraryModule(
      std::shared_ptr<media_library::LibraryRegistry> registry);
  ~MediaLibraryModule() override = default;

  Status install(const PluginModuleContext &ctx) override;
  Status commit(const PluginModuleContext &ctx) override;
  void discard(const PluginModuleContext &ctx) noexcept override;
  void close() noexcept override;

private:
  static int lua_register_library(lua_State *L);

  struct PendingLibrary {
    std::string library_id;
    std::string display_name;
    int priority = 0;
    std::shared_ptr<LuaLibrary> instance;
  };

  struct PluginState {
    std::string plugin_id;
    std::filesystem::path directory;
    lua_State *lua = nullptr;
    std::shared_ptr<PluginExecutor> executor;
    std::vector<PendingLibrary> pending;
    bool committed = false;
  };

  std::shared_ptr<media_library::LibraryRegistry> registry_;
  std::mutex mutex_;
  std::unordered_map<std::string, std::unique_ptr<PluginState>> states_;
};

} // namespace musicd::plugin

#endif // PLUGIN_MEDIA_MEDIA_LIBRARY_MODULE_H
