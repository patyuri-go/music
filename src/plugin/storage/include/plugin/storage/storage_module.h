#ifndef PLUGIN_STORAGE_STORAGE_MODULE_H
#define PLUGIN_STORAGE_STORAGE_MODULE_H

#include "plugin/plugin_host.h"

#include <cstddef>
#include <memory>

namespace storage {
class IStorageReader;
}

namespace musicd::plugin {

// 向插件注入 host.storage.open(entity_id)。
// 存储访问通过注入的 IStorageReader 完成，异步 open 与阻塞读各有独立有界池。
class StorageModule final : public PluginHostModule {
public:
  struct Options {
    Options() = default;

    std::size_t open_threads = 2;
    std::size_t open_queue = 64;
    std::size_t reader_threads = 4;
    std::size_t reader_queue = 64;
    std::size_t max_pending_per_plugin = 32;
  };

  explicit StorageModule(std::shared_ptr<storage::IStorageReader> storage);
  StorageModule(std::shared_ptr<storage::IStorageReader> storage,
                Options options);
  ~StorageModule() override;

  StorageModule(const StorageModule &) = delete;
  StorageModule &operator=(const StorageModule &) = delete;

  Status install(const PluginModuleContext &ctx) override;
  Status commit(const PluginModuleContext &ctx) override;
  void discard(const PluginModuleContext &ctx) noexcept override;
  void close() noexcept override;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace musicd::plugin

#endif // PLUGIN_STORAGE_STORAGE_MODULE_H
