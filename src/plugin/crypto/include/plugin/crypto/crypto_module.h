#ifndef PLUGIN_CRYPTO_CRYPTO_MODULE_H
#define PLUGIN_CRYPTO_CRYPTO_MODULE_H

#include "plugin/plugin_host.h"

#include <memory>

namespace musicd::plugin {

// 向宿主插件注入 host.crypto（通用白名单加密原语）。
// 只暴露固定参数、固定 padding 的底层能力，不提供任意 OpenSSL 对象。
class CryptoModule final : public PluginHostModule {
public:
  CryptoModule();
  ~CryptoModule() override;

  CryptoModule(const CryptoModule &) = delete;
  CryptoModule &operator=(const CryptoModule &) = delete;

  Status install(const PluginModuleContext &ctx) override;
  Status commit(const PluginModuleContext &ctx) override;
  void discard(const PluginModuleContext &ctx) noexcept override;
  void close() noexcept override;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace musicd::plugin

#endif // PLUGIN_CRYPTO_CRYPTO_MODULE_H
