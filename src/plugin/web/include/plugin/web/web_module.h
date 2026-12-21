#ifndef PLUGIN_WEB_WEB_MODULE_H
#define PLUGIN_WEB_WEB_MODULE_H

#include "core/request_cancel.h"
#include "plugin/plugin_host.h"

#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <string>

namespace musicd::plugin {

// 前端/路由扩展：向插件注入 host.register_static / host.register_action，
// 在 /plugins/<plugin_id>/ 下提供独立静态页面与 POST JSON action。
// 模块本身不依赖媒体库、存储或数据库。
class WebModule final : public PluginHostModule {
public:
  struct Options {
    Options() = default;

    // 独立的全局插件 API 池，与 http_api_pool 隔离。
    std::size_t workers = 4;
    std::size_t queue = 64;
    // 0 表示不设统一超时预算。
    int timeout_ms = 30000;
  };

  // 与 HTTP 框架解耦的请求/响应表示，供薄适配层与测试直接调用。
  struct HttpRequest {
    std::string method;
    std::string path;
    std::string body;
  };

  struct HttpResponse {
    int status = 500;
    std::string body;
    std::string content_type = "application/json; charset=utf-8";
    std::map<std::string, std::string> headers;
  };

  using Responder = std::function<void(HttpResponse)>;

  WebModule();
  explicit WebModule(Options options);
  ~WebModule() override;

  WebModule(const WebModule &) = delete;
  WebModule &operator=(const WebModule &) = delete;

  Status install(const PluginModuleContext &ctx) override;
  Status commit(const PluginModuleContext &ctx) override;
  void discard(const PluginModuleContext &ctx) noexcept override;
  void close() noexcept override;

  // 处理一次 /plugins/... 请求。cancel 可为空；为空时模块按统一超时创建
  // 取消令牌。响应最多回调一次；客户端断开时不回调。
  void handle_http(HttpRequest request, std::shared_ptr<RequestCancel> cancel,
                   Responder responder);
  void handle_http(HttpRequest request, Responder responder);

  // 在指定端口挂载 /plugins/(.*) 路由。必须在 Drogon app().run() 前调用。
  void mount_http(int port);

private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

} // namespace musicd::plugin

#endif // PLUGIN_WEB_WEB_MODULE_H
