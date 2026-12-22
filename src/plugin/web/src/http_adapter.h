#ifndef PLUGIN_WEB_HTTP_ADAPTER_H
#define PLUGIN_WEB_HTTP_ADAPTER_H

// Drogon 异步路由与插件 dispatch 之间的适配层。
//
// 这一层的唯一职责是「把一次异步 dispatch 的结果恰好一次地写回 Drogon」：
//   * dispatch 可能在任意线程、任意时刻调用 responder，也可能在进入
//     handle_adapter_request 期间同步返回；
//   * 客户端可能在这之前断连，或者请求预算到期；
//   * 无论哪条路径先到，Drogon callback 只能被调用一次。
//
// 状态所有权：responder 必须持有 HttpAdapterState 的强引用。dispatch 是异步
// 的，handle_adapter_request 返回之后 responder 仍然要能写回响应；只留
// weak 引用会让状态随函数返回析构，响应被静默丢弃。

#include "core/request_cancel.h"
#include "http/server.h"
#include "plugin/web/web_module.h"

#include <trantor/net/EventLoop.h>

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

namespace musicd::plugin::detail {

// 一次 HTTP 适配请求的可变状态。
struct HttpAdapterState {
  std::shared_ptr<RequestCancel> cancel;
  // 连接存活探测。为空表示无法探测（例如进程内直接调用），此时只依据
  // cancel 判断是否放弃。
  std::function<bool()> alive;
  trantor::EventLoop *loop = nullptr;
  trantor::TimerId timer = 0;
  std::mutex mutex;
  bool done = false;
  std::function<void(const http_server::ResponsePtr &)> callback;
};

// 恰好一次：先置 done，再撤销 timer，最后在锁外回调。
// response 为空表示不写回（断连或客户端已放弃），业务 callback 不会被调用。
void finish_adapter_http(const std::shared_ptr<HttpAdapterState> &state,
                         const http_server::ResponsePtr &response);

// 检查一次状态：连接断开 -> 放弃；预算到期 -> 504；其他取消 -> 不写回。
// 返回 true 表示本次调用结束（已 finish 或此前已完成）。
bool poll_adapter_http(const std::shared_ptr<HttpAdapterState> &state);

// 按 50ms 周期轮询 poll_adapter_http；状态无 loop 时什么也不做。
void arm_adapter_timer(const std::shared_ptr<HttpAdapterState> &state);

using AdapterDispatch =
    std::function<void(WebModule::HttpRequest, std::shared_ptr<RequestCancel>,
                       WebModule::Responder)>;

// 注册路由时传入的 Drogon 异步 handler 主体。
void handle_adapter_request(
    const AdapterDispatch &dispatch, int timeout_ms,
    const http_server::RequestPtr &req,
    std::function<void(const http_server::ResponsePtr &)> callback,
    std::string tail);

} // namespace musicd::plugin::detail

#endif // PLUGIN_WEB_HTTP_ADAPTER_H
