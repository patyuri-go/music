#ifndef PLUGIN_SETTINGS_SETTINGS_MODULE_H
#define PLUGIN_SETTINGS_SETTINGS_MODULE_H

#include "plugin/plugin_host.h"

#include <memory>

namespace musicd::plugin {

// 向宿主插件注入 host.settings（read / write），管理该插件目录下的
// settings.json。配置内容完全由插件支配，宿主只按 JSON 读写。
class SettingsModule final : public PluginHostModule {
public:
  SettingsModule();
  ~SettingsModule() override;

  SettingsModule(const SettingsModule &) = delete;
  SettingsModule &operator=(const SettingsModule &) = delete;

  Status install(const PluginModuleContext &ctx) override;
  Status commit(const PluginModuleContext &ctx) override;
  void discard(const PluginModuleContext &ctx) noexcept override;
  void close() noexcept override;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace musicd::plugin

#endif // PLUGIN_SETTINGS_SETTINGS_MODULE_H
