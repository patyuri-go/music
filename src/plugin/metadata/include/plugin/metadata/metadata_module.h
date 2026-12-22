#ifndef PLUGIN_METADATA_METADATA_MODULE_H
#define PLUGIN_METADATA_METADATA_MODULE_H

#include "plugin/plugin_host.h"

#include <cstddef>
#include <memory>

namespace musicd::plugin {

// 向插件注入 host.metadata.scan(reader)：从可 seek 的宿主字节流扫描曲目元数据。
class MetadataModule final : public PluginHostModule {
public:
  struct Options {
    Options() = default;

    std::size_t scan_threads = 2;
    std::size_t scan_queue = 64;
    std::size_t max_pending_per_plugin = 16;
  };

  MetadataModule();
  explicit MetadataModule(Options options);
  ~MetadataModule() override;

  MetadataModule(const MetadataModule &) = delete;
  MetadataModule &operator=(const MetadataModule &) = delete;

  Status install(const PluginModuleContext &ctx) override;
  Status commit(const PluginModuleContext &ctx) override;
  void discard(const PluginModuleContext &ctx) noexcept override;
  void close() noexcept override;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace musicd::plugin

#endif // PLUGIN_METADATA_METADATA_MODULE_H
