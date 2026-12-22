#ifndef PLUGIN_LIBRARY_LIBRARY_MODULE_H
#define PLUGIN_LIBRARY_LIBRARY_MODULE_H

#include "plugin/plugin_host.h"

#include <cstddef>
#include <memory>

namespace media_library {
class LibraryRegistry;
}

namespace musicd::plugin {

// 向插件注入 host.library：
//
//   host.library.list()             列出注册表中的库、健康状态与能力
//   host.library.open(id, caps)     返回库句柄；caps 是调用方声明的能力
//
// 句柄上的写方法直接对应 LibraryWriter 的分批原语（每次调用一个事务），
// search 对应 Searcher。所有写/search 调用都返回 awaitable，在独立池上
// 执行；每次调用单独 acquire 一次租约，结束后立即 finish 归还名额。
class LibraryRegistryModule final : public PluginHostModule {
public:
  struct Options {
    Options() = default;

    std::size_t threads = 2;
    std::size_t queue = 32;
    std::size_t max_pending_per_plugin = 16;
  };

  explicit LibraryRegistryModule(
      std::shared_ptr<media_library::LibraryRegistry> registry);
  LibraryRegistryModule(std::shared_ptr<media_library::LibraryRegistry> registry,
                        Options options);
  ~LibraryRegistryModule() override;

  LibraryRegistryModule(const LibraryRegistryModule &) = delete;
  LibraryRegistryModule &operator=(const LibraryRegistryModule &) = delete;

  Status install(const PluginModuleContext &ctx) override;
  Status commit(const PluginModuleContext &ctx) override;
  void discard(const PluginModuleContext &ctx) noexcept override;
  void close() noexcept override;

  // 实现细节。公开只是为了让实现文件能在 namespace 作用域定义与引用；
  // 外部代码不要依赖这个类型。
  struct Impl;

private:
  std::shared_ptr<Impl> impl_;
};

} // namespace musicd::plugin

#endif // PLUGIN_LIBRARY_LIBRARY_MODULE_H
