#include "plugin/web/web_module.h"

#include "action_handler.h"
#include "action_pool.h"
#include "core/json_util.h"
#include "http/server.h"
#include "plugin/json_convert.h"
#include "protocol/error.h"
#include "static_handler.h"
#include "web_internal.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace musicd::plugin::detail {

WebModule::HttpResponse make_error_response(const Error &error) {
  Json::Value detail(Json::objectValue);
  detail["code"] = std::string(error_code_name(error.code));
  detail["message"] = error.message;
  if (!error.library_id.empty()) {
    detail["library_id"] = error.library_id;
  }
  if (!error.capability.empty()) {
    detail["capability"] = error.capability;
  }
  if (error.restriction.has_value()) {
    detail["restriction"] =
        std::string(restriction_code_name(*error.restriction));
  }
  detail["retryable"] = error.retryable;
  if (error.retry_after.has_value()) {
    detail["retry_after"] = static_cast<Json::Int64>(*error.retry_after);
  }

  Json::Value body(Json::objectValue);
  body["error"] = detail;

  WebModule::HttpResponse response;
  response.status = protocol::status_of(error.code);
  response.body = json_util::dump(body);
  if (error.retry_after.has_value()) {
    response.headers["Retry-After"] = std::to_string(*error.retry_after);
  }
  return response;
}

WebModule::HttpResponse
make_error_response(ErrorCode code, std::string message, bool retryable,
                    std::optional<std::int64_t> retry_after) {
  Error error = Error::make(code, std::move(message));
  error.retryable = retryable;
  error.retry_after = retry_after;
  return make_error_response(error);
}

WebModule::HttpResponse make_method_not_allowed() {
  WebModule::HttpResponse response =
      make_error_response(ErrorCode::Unsupported, "method not allowed");
  response.status = 405;
  return response;
}

std::string upper_method(const std::string &method) {
  std::string out = method;
  std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
    return static_cast<char>(std::toupper(c));
  });
  return out;
}

} // namespace musicd::plugin::detail

namespace musicd::plugin {
namespace {

using detail::ActionEntry;
using detail::CommittedState;
using detail::PluginStage;
using detail::PluginState;

sol::variadic_results reject_registration(sol::state_view view,
                                          const std::string &message) {
  sol::variadic_results out;
  out.push_back(sol::object(view.lua_state(), sol::lua_nil));
  sol::table error = view.create_table(0, 3);
  error["code"] = "invalid_request";
  error["message"] = message;
  error["retryable"] = false;
  out.push_back(error);
  return out;
}

sol::variadic_results accept_registration(sol::state_view view) {
  sol::variadic_results out;
  out.push_back(sol::make_object(view.lua_state(), true));
  return out;
}

// 注册失败一律 fail-closed：即使脚本忽略了返回值，commit 也会失败。
sol::variadic_results
fail_registration(const std::shared_ptr<PluginState> &state,
                  sol::state_view view, std::string message) {
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->fatal_error.empty()) {
      state->fatal_error = message;
    }
  }
  return reject_registration(view, message);
}

bool registration_stage_ok(const std::shared_ptr<PluginState> &state) {
  std::lock_guard<std::mutex> lock(state->mutex);
  return !state->closed && state->stage == PluginStage::Pending;
}

bool path_within(const std::filesystem::path &root,
                 const std::filesystem::path &candidate) {
  auto r = root.begin();
  auto c = candidate.begin();
  for (; r != root.end(); ++r, ++c) {
    if (c == candidate.end() || *r != *c) {
      return false;
    }
  }
  return c != candidate.end();
}

// ---------------------------------------------------------------------------
// Drogon 适配层

struct AdapterState {
  std::shared_ptr<RequestCancel> cancel;
  std::weak_ptr<trantor::TcpConnection> connection;
  trantor::EventLoop *loop = nullptr;
  trantor::TimerId timer = 0;
  std::mutex mutex;
  bool done = false;
  std::function<void(const http_server::ResponsePtr &)> callback;
};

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

// 恰好一次：先置 done，再撤销 timer，最后在锁外回调。
// 断连时 response 为空：连接已经没了，不再调用业务 callback。
void finish_http(const std::shared_ptr<AdapterState> &state,
                 http_server::ResponsePtr response) {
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

void arm_disconnect_timer(const std::shared_ptr<AdapterState> &state) {
  auto connection = state->connection.lock();
  if (!connection) {
    return;
  }
  trantor::EventLoop *loop = connection->getLoop();
  if (loop == nullptr) {
    return;
  }

  const std::weak_ptr<AdapterState> weak = state;
  const trantor::TimerId id = loop->runEvery(0.05, [weak]() {
    auto current = weak.lock();
    if (!current) {
      return;
    }
    {
      std::lock_guard<std::mutex> lock(current->mutex);
      if (current->done) {
        return;
      }
    }
    auto connection = current->connection.lock();
    if (!connection || !connection->connected()) {
      current->cancel->cancel(StopReason::ClientGone);
      finish_http(current, nullptr);
      return;
    }
    if (current->cancel->expired()) {
      current->cancel->cancel(StopReason::Deadline);
    }
    if (!current->cancel->should_stop()) {
      return;
    }
    if (current->cancel->reason() == StopReason::Deadline) {
      finish_http(current,
                  to_drogon(detail::make_error_response(
                      ErrorCode::Timeout, "request deadline exceeded")));
    } else {
      finish_http(current, nullptr);
    }
  });

  // timer 可能已经触发并完成，此时立即撤销。
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->done) {
      loop->invalidateTimer(id);
      return;
    }
    state->loop = loop;
    state->timer = id;
  }
}

using Dispatch =
    std::function<void(WebModule::HttpRequest, std::shared_ptr<RequestCancel>,
                       WebModule::Responder)>;

void handle_adapter_request(
    const Dispatch &dispatch, int timeout_ms,
    const http_server::RequestPtr &req,
    std::function<void(const http_server::ResponsePtr &)> callback,
    std::string tail) {
  std::shared_ptr<RequestCancel> cancel;
  if (timeout_ms > 0) {
    cancel = std::make_shared<RequestCancel>(monotonic_ms() + timeout_ms);
  } else {
    cancel = std::make_shared<RequestCancel>();
  }

  auto state = std::make_shared<AdapterState>();
  state->cancel = cancel;
  state->callback = std::move(callback);
  if (req) {
    state->connection = req->getConnectionPtr();
  }
  arm_disconnect_timer(state);

  WebModule::HttpRequest request;
  request.method = req ? std::string(req->methodString()) : std::string("GET");
  request.path = "/plugins/" + tail;
  request.body = req ? std::string(req->body()) : std::string();

  std::weak_ptr<AdapterState> weak_state = state;
  dispatch(std::move(request), std::move(cancel),
           [weak_state](WebModule::HttpResponse response) {
             auto current = weak_state.lock();
             if (!current) {
               return;
             }
             finish_http(current, to_drogon(response));
           });
}

} // namespace

// ---------------------------------------------------------------------------
// WebModule::Impl

struct WebModule::Impl {
  explicit Impl(Options in)
      : options(in),
        pool(in.workers == 0 ? 1 : in.workers, in.queue == 0 ? 1 : in.queue) {}

  Options options;
  mutable std::mutex states_mutex;
  std::map<std::string, std::shared_ptr<detail::PluginState>> states;
  detail::ActionPool pool;
  void dispatch_http(WebModule::HttpRequest request,
                     std::shared_ptr<RequestCancel> cancel,
                     WebModule::Responder responder);
  std::atomic<bool> close_started{false};
  std::atomic<bool> mounted{false};
};

WebModule::WebModule() : impl_(std::make_shared<Impl>(Options{})) {}

WebModule::WebModule(Options options)
    : impl_(std::make_shared<Impl>(options)) {}

WebModule::~WebModule() { close(); }

Status WebModule::install(const PluginModuleContext &ctx) {
  auto impl = impl_;
  if (!impl || impl->close_started.load()) {
    return Status::failure(Error::make(ErrorCode::Internal, "web 模块不可用"));
  }
  if (ctx.lua.lua_state() == nullptr || !ctx.host_table.valid() ||
      !ctx.executor) {
    return Status::failure(
        Error::make(ErrorCode::InvalidRequest, "插件上下文不可用"));
  }

  std::error_code ec;
  const std::filesystem::path root =
      std::filesystem::weakly_canonical(ctx.directory, ec);
  if (ec || root.empty() || !std::filesystem::is_directory(root, ec) || ec) {
    return Status::failure(Error::make(ErrorCode::Internal, "插件目录不可用"));
  }

  auto state = std::make_shared<detail::PluginState>();
  state->plugin_id = ctx.plugin_id;
  state->plugin_root = root;
  state->executor = ctx.executor;

  {
    std::lock_guard<std::mutex> lock(impl->states_mutex);
    if (impl->close_started.load()) {
      return Status::failure(
          Error::make(ErrorCode::Internal, "web 模块已关闭"));
    }
    if (impl->states.count(ctx.plugin_id) != 0) {
      return Status::failure(Error::make(
          ErrorCode::Internal, "该插件已安装 host.register_static/action"));
    }
    impl->states.emplace(ctx.plugin_id, state);
  }

  const std::weak_ptr<detail::PluginState> weak = state;

  auto register_static =
      [weak](sol::this_state ts,
             sol::variadic_args args) -> sol::variadic_results {
    sol::state_view view = ts;
    auto state = weak.lock();
    if (!state) {
      return reject_registration(view, "插件已关闭");
    }
    if (!registration_stage_ok(state)) {
      return reject_registration(view, "register_static 仅能在 setup 阶段调用");
    }
    if (args.size() < 1) {
      return fail_registration(state, view, "register_static 需要一个表参数");
    }
    const sol::object arg = args[0];
    if (arg.get_type() != sol::type::table) {
      return fail_registration(state, view, "register_static 需要一个表参数");
    }
    const sol::table table = arg.as<sol::table>();
    const sol::object dir_obj = table.get<sol::object>("dir");
    if (dir_obj.get_type() != sol::type::string) {
      return fail_registration(state, view, "dir 必须是字符串");
    }

    std::filesystem::path canonical_root;
    std::string error;
    if (!detail::validate_static_directory(state->plugin_root,
                                           dir_obj.as<std::string>(),
                                           canonical_root, error)) {
      return fail_registration(state, view, error);
    }

    bool duplicate = false;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->closed || state->stage != PluginStage::Pending) {
        return reject_registration(view,
                                   "register_static 仅能在 setup 阶段调用");
      }
      duplicate = state->pending_static.has_value();
      if (!duplicate) {
        state->pending_static = canonical_root;
      }
    }
    if (duplicate) {
      return fail_registration(state, view, "每个插件只能注册一个静态目录");
    }
    return accept_registration(view);
  };

  auto register_action =
      [weak](sol::this_state ts,
             sol::variadic_args args) -> sol::variadic_results {
    sol::state_view view = ts;
    auto state = weak.lock();
    if (!state) {
      return reject_registration(view, "插件已关闭");
    }
    if (!registration_stage_ok(state)) {
      return reject_registration(view, "register_action 仅能在 setup 阶段调用");
    }
    if (args.size() < 1) {
      return fail_registration(state, view, "register_action 需要一个表参数");
    }
    const sol::object arg = args[0];
    if (arg.get_type() != sol::type::table) {
      return fail_registration(state, view, "register_action 需要一个表参数");
    }
    const sol::table table = arg.as<sol::table>();
    const sol::object path_obj = table.get<sol::object>("path");
    const sol::object handler_obj = table.get<sol::object>("handler");
    if (path_obj.get_type() != sol::type::string) {
      return fail_registration(state, view, "path 必须是字符串");
    }
    if (handler_obj.get_type() != sol::type::function) {
      return fail_registration(state, view, "handler 必须是函数");
    }

    const std::string path = path_obj.as<std::string>();
    std::string error;
    if (!detail::validate_action_path(path, error)) {
      return fail_registration(state, view, error);
    }

    lua_State *L = view.lua_state();
    sol::stack::push(L, handler_obj);
    const int ref = luaL_ref(L, LUA_REGISTRYINDEX);

    bool accepted = false;
    bool stage_ok = true;
    bool duplicate = false;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      stage_ok = !state->closed && state->stage == PluginStage::Pending;
      if (stage_ok) {
        duplicate = state->pending_actions.count(path) != 0;
        if (!duplicate) {
          state->pending_actions.emplace(path, ActionEntry{ref});
          accepted = true;
        }
      }
    }

    if (accepted) {
      return accept_registration(view);
    }

    luaL_unref(L, LUA_REGISTRYINDEX, ref);
    if (!stage_ok) {
      return reject_registration(view, "register_action 仅能在 setup 阶段调用");
    }
    return fail_registration(state, view, "action 路径重复: " + path);
  };

  try {
    sol::table host_table = ctx.host_table;
    host_table.set_function("register_static", register_static);
    host_table.set_function("register_action", register_action);
  } catch (const std::exception &exception) {
    {
      std::lock_guard<std::mutex> lock(impl->states_mutex);
      impl->states.erase(ctx.plugin_id);
    }
    return Status::failure(
        Error::make(ErrorCode::Internal,
                    std::string("注入 host.register_static/action 失败: ") +
                        exception.what()));
  } catch (...) {
    {
      std::lock_guard<std::mutex> lock(impl->states_mutex);
      impl->states.erase(ctx.plugin_id);
    }
    return Status::failure(Error::make(
        ErrorCode::Internal, "注入 host.register_static/action 失败"));
  }

  return Status::success();
}

Status WebModule::commit(const PluginModuleContext &ctx) {
  auto impl = impl_;
  if (!impl) {
    return Status::failure(Error::make(ErrorCode::Internal, "web 模块不可用"));
  }

  std::shared_ptr<detail::PluginState> state;
  {
    std::lock_guard<std::mutex> lock(impl->states_mutex);
    const auto it = impl->states.find(ctx.plugin_id);
    if (it == impl->states.end()) {
      return Status::failure(
          Error::make(ErrorCode::Internal, "插件未安装 web 模块"));
    }
    state = it->second;
  }

  std::optional<std::filesystem::path> static_root;
  std::map<std::string, ActionEntry> actions;
  std::shared_ptr<PluginExecutor> executor;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->closed || state->stage != PluginStage::Pending) {
      return Status::failure(
          Error::make(ErrorCode::Internal, "插件 web 状态不可提交"));
    }
    if (!state->fatal_error.empty()) {
      return Status::failure(
          Error::make(ErrorCode::InvalidRequest, state->fatal_error));
    }
    static_root = state->pending_static;
    actions = state->pending_actions;
    executor = state->executor;
  }

  if (static_root.has_value()) {
    std::error_code ec;
    const bool exists = std::filesystem::is_directory(*static_root, ec);
    const bool contained = !ec && path_within(state->plugin_root, *static_root);
    if (!exists || !contained) {
      return Status::failure(
          Error::make(ErrorCode::InvalidRequest, "静态目录已失效"));
    }
  }

  auto committed = std::make_shared<detail::CommittedState>();
  committed->executor = std::move(executor);
  committed->static_root = static_root;
  committed->actions = std::move(actions);

  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->closed || state->stage != PluginStage::Pending) {
      return Status::failure(
          Error::make(ErrorCode::Internal, "插件 web 状态不可提交"));
    }
    state->committed = std::move(committed);
    state->stage = PluginStage::Committed;
    state->pending_static.reset();
    state->pending_actions.clear();
  }

  return Status::success();
}

void WebModule::discard(const PluginModuleContext &ctx) noexcept {
  try {
    auto impl = impl_;
    if (!impl) {
      return;
    }

    std::shared_ptr<detail::PluginState> state;
    {
      std::lock_guard<std::mutex> lock(impl->states_mutex);
      const auto it = impl->states.find(ctx.plugin_id);
      if (it == impl->states.end()) {
        return;
      }
      state = it->second;
      impl->states.erase(it);
    }

    std::vector<int> refs;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->stage == PluginStage::Discarded && state->closed) {
        return;
      }
      state->stage = PluginStage::Discarded;
      state->closed = true;
      if (state->committed) {
        for (const auto &entry : state->committed->actions) {
          refs.push_back(entry.second.lua_ref);
        }
        state->committed.reset();
      }
      for (const auto &entry : state->pending_actions) {
        refs.push_back(entry.second.lua_ref);
      }
      state->pending_actions.clear();
      state->pending_static.reset();
    }

    impl->pool.cancel_plugin(ctx.plugin_id);

    lua_State *L = ctx.lua.lua_state();
    if (L != nullptr) {
      for (const int ref : refs) {
        if (ref != LUA_NOREF && ref != LUA_REFNIL) {
          luaL_unref(L, LUA_REGISTRYINDEX, ref);
        }
      }
    }
  } catch (...) {
  }
}

void WebModule::close() noexcept {
  try {
    auto impl = impl_;
    if (!impl) {
      return;
    }
    if (impl->close_started.exchange(true)) {
      return;
    }

    std::vector<std::string> ids;
    {
      std::lock_guard<std::mutex> lock(impl->states_mutex);
      for (auto &pair : impl->states) {
        {
          std::lock_guard<std::mutex> state_lock(pair.second->mutex);
          pair.second->stage = PluginStage::Discarded;
          pair.second->closed = true;
          pair.second->committed.reset();
          pair.second->pending_actions.clear();
          pair.second->pending_static.reset();
        }
        ids.push_back(pair.first);
      }
      impl->states.clear();
    }

    for (const auto &id : ids) {
      impl->pool.cancel_plugin(id);
    }
    impl->pool.stop();
  } catch (...) {
  }
}

void WebModule::Impl::dispatch_http(HttpRequest request,
                                    std::shared_ptr<RequestCancel> cancel,
                                    WebModule::Responder responder) {
  if (!responder) {
    return;
  }
  if (!cancel) {
    cancel = std::make_shared<RequestCancel>();
  }

  const auto not_found = [&responder]() {
    responder(
        detail::make_error_response(ErrorCode::NotFound, "插件页面不存在"));
  };

  std::string path = request.path;
  const std::size_t cut = path.find_first_of("?#");
  if (cut != std::string::npos) {
    path.resize(cut);
  }

  constexpr const char *kPrefix = "/plugins/";
  constexpr std::size_t kPrefixLen = 9;
  if (path.compare(0, kPrefixLen, kPrefix) != 0) {
    not_found();
    return;
  }

  std::string rest = path.substr(kPrefixLen);
  if (rest.empty()) {
    not_found();
    return;
  }

  std::string plugin_id;
  std::string tail;
  const std::size_t slash = rest.find('/');
  if (slash == std::string::npos) {
    plugin_id = std::move(rest);
  } else {
    plugin_id = rest.substr(0, slash);
    tail = rest.substr(slash + 1);
  }
  if (plugin_id.empty()) {
    not_found();
    return;
  }

  std::shared_ptr<detail::PluginState> state;
  {
    std::lock_guard<std::mutex> lock(states_mutex);
    const auto it = states.find(plugin_id);
    if (it != states.end()) {
      state = it->second;
    }
  }
  if (!state) {
    not_found();
    return;
  }

  std::shared_ptr<detail::CommittedState> committed;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!state->closed && state->stage == PluginStage::Committed) {
      committed = state->committed;
    }
  }
  if (!committed) {
    not_found();
    return;
  }

  const std::string method = detail::upper_method(request.method);
  const bool api_namespace = tail == "api" || tail.compare(0, 4, "api/") == 0;

  if (api_namespace) {
    const std::string action_path =
        tail.size() > 4 ? "/" + tail.substr(4) : std::string("/");
    const auto action = committed->actions.find(action_path);
    if (action == committed->actions.end()) {
      not_found();
      return;
    }
    if (method != "POST") {
      responder(detail::make_method_not_allowed());
      return;
    }
    if (cancel->should_stop()) {
      if (cancel->reason() == StopReason::Deadline) {
        responder(detail::make_error_response(ErrorCode::Timeout,
                                              "request deadline exceeded"));
      }
      return;
    }

    Json::Value input;
    std::string error;
    if (!detail::parse_action_body(request.body, input, error)) {
      responder(detail::make_error_response(ErrorCode::InvalidRequest, error));
      return;
    }

    const Responder busy_responder = responder;
    auto task = detail::make_action_task(
        committed, plugin_id, action->second.lua_ref, std::move(input), cancel,
        std::move(responder));
    switch (pool.submit(std::move(task))) {
    case detail::ActionPoolSubmit::Accepted:
      return;
    case detail::ActionPoolSubmit::QueueFull:
    case detail::ActionPoolSubmit::Stopping:
      busy_responder(detail::make_error_response(
          ErrorCode::ProviderUnavailable, "插件 action 池已满", true, 1));
      return;
    }
    return;
  }

  if (!committed->static_root.has_value()) {
    not_found();
    return;
  }
  if (method != "GET" && method != "HEAD") {
    responder(detail::make_method_not_allowed());
    return;
  }
  responder(
      detail::serve_static(*committed->static_root, tail, method == "HEAD"));
}

void WebModule::handle_http(HttpRequest request,
                            std::shared_ptr<RequestCancel> cancel,
                            Responder responder) {
  auto impl = impl_;
  if (!impl) {
    if (responder) {
      responder(
          detail::make_error_response(ErrorCode::Internal, "web 模块不可用"));
    }
    return;
  }
  impl->dispatch_http(std::move(request), std::move(cancel),
                      std::move(responder));
}

void WebModule::handle_http(HttpRequest request, Responder responder) {
  std::shared_ptr<RequestCancel> cancel;
  const int timeout_ms = impl_ ? impl_->options.timeout_ms : 0;
  if (timeout_ms > 0) {
    cancel = std::make_shared<RequestCancel>(monotonic_ms() + timeout_ms);
  } else {
    cancel = std::make_shared<RequestCancel>();
  }
  handle_http(std::move(request), std::move(cancel), std::move(responder));
}

void WebModule::mount_http(int port) {
  auto impl = impl_;
  if (!impl || port <= 0) {
    return;
  }
  if (impl->mounted.exchange(true)) {
    return;
  }

  const int timeout_ms = impl->options.timeout_ms;
  const std::weak_ptr<Impl> weak = impl;
  const Dispatch dispatch = [weak](HttpRequest request,
                                   std::shared_ptr<RequestCancel> cancel,
                                   Responder responder) {
    auto impl = weak.lock();
    if (!impl) {
      responder(
          detail::make_error_response(ErrorCode::Internal, "web 模块不可用"));
      return;
    }
    impl->dispatch_http(std::move(request), std::move(cancel),
                        std::move(responder));
  };

  const drogon::HttpMethod methods[] = {
      drogon::Get,    drogon::Head,  drogon::Post,   drogon::Put,
      drogon::Delete, drogon::Patch, drogon::Options};

  for (const auto method : methods) {
    http_server::onPortRegexAsync(
        port, method, "/plugins/(.*)",
        [dispatch, timeout_ms](
            const http_server::RequestPtr &req,
            std::function<void(const http_server::ResponsePtr &)> callback,
            std::string tail) {
          handle_adapter_request(dispatch, timeout_ms, req, std::move(callback),
                                 std::move(tail));
        });
  }
}

} // namespace musicd::plugin
