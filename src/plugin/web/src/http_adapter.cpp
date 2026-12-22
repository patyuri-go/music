#include "http_adapter.h"

#include "core/json_util.h"
#include "protocol/error.h"
#include "web_internal.h"

#include <drogon/HttpResponse.h>

namespace musicd::plugin::detail {
namespace {

http_server::ResponsePtr to_drogon(const WebModule::HttpResponse &response) {
  auto out = drogon::HttpResponse::newHttpResponse();
  out->setStatusCode(static_cast<drogon::HttpStatusCode>(response.status));
  out->setContentTypeString(response.content_type);
  out->setBody(response.body);
  for (const auto &header : response.headers) {
    out->addHeader(header.first, header.second);
  }
  return out;
}

} // namespace

void finish_adapter_http(const std::shared_ptr<HttpAdapterState> &state,
                         const http_server::ResponsePtr &response) {
  std::function<void(const http_server::ResponsePtr &)> callback;
  trantor::EventLoop *loop = nullptr;
  trantor::TimerId timer = 0;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->done) {
      return;
    }
    state->done = true;
    callback = std::move(state->callback);
    state->callback = nullptr;
    loop = state->loop;
    state->loop = nullptr;
    timer = state->timer;
    state->timer = 0;
  }
  if (loop != nullptr && timer != 0) {
    loop->invalidateTimer(timer);
  }
  if (callback && response) {
    callback(std::move(response));
  }
}

bool poll_adapter_http(const std::shared_ptr<HttpAdapterState> &state) {
  std::function<bool()> alive;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->done) {
      return true;
    }
    alive = state->alive;
  }

  if (alive && !alive()) {
    state->cancel->cancel(StopReason::ClientGone);
    finish_adapter_http(state, nullptr);
    return true;
  }
  if (state->cancel->expired()) {
    state->cancel->cancel(StopReason::Deadline);
  }
  if (!state->cancel->should_stop()) {
    return false;
  }
  if (state->cancel->reason() == StopReason::Deadline) {
    finish_adapter_http(
        state, to_drogon(make_error_response(ErrorCode::Timeout,
                                             "request deadline exceeded")));
  } else {
    finish_adapter_http(state, nullptr);
  }
  return true;
}

void arm_adapter_timer(const std::shared_ptr<HttpAdapterState> &state) {
  trantor::EventLoop *loop = state->loop;
  if (loop == nullptr) {
    return;
  }

  const std::weak_ptr<HttpAdapterState> weak = state;
  const trantor::TimerId id = loop->runEvery(0.05, [weak]() {
    auto current = weak.lock();
    if (!current) {
      return;
    }
    poll_adapter_http(current);
  });

  // timer 可能已经触发并完成，此时立即撤销。
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!state->done) {
      state->timer = id;
      return;
    }
  }
  loop->invalidateTimer(id);
}

void handle_adapter_request(
    const AdapterDispatch &dispatch, int timeout_ms,
    const http_server::RequestPtr &req,
    std::function<void(const http_server::ResponsePtr &)> callback,
    std::string tail) {
  std::shared_ptr<RequestCancel> cancel;
  if (timeout_ms > 0) {
    cancel = std::make_shared<RequestCancel>(monotonic_ms() + timeout_ms);
  } else {
    cancel = std::make_shared<RequestCancel>();
  }

  auto state = std::make_shared<HttpAdapterState>();
  state->cancel = cancel;
  state->callback = std::move(callback);
  if (req) {
    const std::weak_ptr<trantor::TcpConnection> connection =
        req->getConnectionPtr();
    if (auto locked = connection.lock()) {
      state->loop = locked->getLoop();
      state->alive = [connection]() {
        auto current = connection.lock();
        return current && current->connected();
      };
    }
  }
  arm_adapter_timer(state);

  WebModule::HttpRequest request;
  request.method = req ? std::string(req->methodString()) : std::string("GET");
  request.path = "/plugins/" + tail;
  request.body = req ? std::string(req->body()) : std::string();

  // 必须强持有 state：dispatch 异步返回，函数返回后状态仍要活着。
  dispatch(std::move(request), std::move(cancel),
           [state](WebModule::HttpResponse response) {
             finish_adapter_http(state, to_drogon(response));
           });
}

} // namespace musicd::plugin::detail
