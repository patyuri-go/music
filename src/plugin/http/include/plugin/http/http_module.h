#ifndef PLUGIN_HTTP_HTTP_MODULE_H
#define PLUGIN_HTTP_HTTP_MODULE_H

#include "net/http_client.h"
#include "plugin/plugin_host.h"

#include <cstddef>
#include <functional>
#include <memory>

namespace musicd::plugin {

// 向宿主插件注入 host.http（request 与流式 open_stream）。
// 传输层通过 TransportFactory 注入，默认使用 http_client::Client。
class HttpModule final : public PluginHostModule {
public:
  using TransportFactory =
      std::function<std::unique_ptr<http_client::HttpTransport>(
          const http_client::Url &base)>;

  struct Options {
    Options() = default;

    std::size_t worker_threads = 4;
    std::size_t stream_worker_threads = 4;
    std::size_t max_pending_per_plugin = 32;
    TransportFactory transport_factory;
  };

  HttpModule();
  explicit HttpModule(Options options);
  ~HttpModule() override;

  HttpModule(const HttpModule &) = delete;
  HttpModule &operator=(const HttpModule &) = delete;

  Status install(const PluginModuleContext &ctx) override;
  Status commit(const PluginModuleContext &ctx) override;
  void discard(const PluginModuleContext &ctx) noexcept override;
  void close() noexcept override;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace musicd::plugin

#endif // PLUGIN_HTTP_HTTP_MODULE_H
