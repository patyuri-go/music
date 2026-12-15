#include "plugin/http/http_module.h"

#include "plugin/http/pending_request.h"
#include "url_resolve.h"
#include "worker_pool.h"

#include <sol/sol.hpp>
#include <sol/utility/is_integer.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <utility>
#include <vector>

namespace musicd::plugin {
namespace {

constexpr const char *kPendingMeta = "musicd.http.pending";
constexpr int kMaxRedirects = 5;

std::string lower_ascii(std::string text) {
  for (char &c : text) {
    const unsigned char u = static_cast<unsigned char>(c);
    if (u >= 'A' && u <= 'Z') {
      c = static_cast<char>(u - 'A' + 'a');
    }
  }
  return text;
}

bool valid_token(const std::string &text) {
  if (text.empty()) {
    return false;
  }
  for (const unsigned char c : text) {
    const bool alpha = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    const bool digit = c >= '0' && c <= '9';
    const bool symbol = c == '!' || c == '#' || c == '$' || c == '%' ||
                        c == '&' || c == '\'' || c == '*' || c == '+' ||
                        c == '-' || c == '.' || c == '^' || c == '_' ||
                        c == '`' || c == '|' || c == '~';
    if (!alpha && !digit && !symbol) {
      return false;
    }
  }
  return true;
}

bool has_disallowed_url_char(const std::string &url) {
  for (const unsigned char c : url) {
    if (c <= 0x20 || c == 0x7F) {
      return true;
    }
  }
  return false;
}

bool contains_crlf(const std::string &text) {
  return text.find('\r') != std::string::npos ||
         text.find('\n') != std::string::npos;
}

std::int64_t steady_now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// host.http.request 的失败返回值：nil, {code, message, retryable}。
// raw lua_CFunction 只取栈顶 2 个值作为返回值，因此不必清空栈。
int reject(lua_State *L, const char *code, const std::string &message,
           bool retryable = false) {
  sol::state_view view(L);
  sol::table error = view.create_table(0, 3);
  error["code"] = std::string(code);
  error["message"] = message;
  error["retryable"] = retryable;
  sol::stack::push(L, sol::lua_nil);
  sol::stack::push(L, error);
  return 2;
}

using PendingPtr = std::shared_ptr<PendingRequest>;

// 按 metatable 名取回请求句柄；sol2 没有等价的 testudata 封装。
PendingPtr *pending_at(lua_State *L, int index) {
  void *memory = luaL_testudata(L, index, kPendingMeta);
  if (memory == nullptr) {
    return nullptr;
  }
  return static_cast<PendingPtr *>(memory);
}

int push_handle(lua_State *L, PendingPtr pending) {
  // 句柄是 full userdata，内部用 placement new 放 shared_ptr；
  // __gc 元方法负责析构，保持与 sol::usertype 无关的稳定地址。
  void *memory = lua_newuserdatauv(L, sizeof(PendingPtr), 0);
  new (memory) PendingPtr(std::move(pending));
  sol::state_view view(L);
  sol::object metatable = view.registry()[kPendingMeta];
  sol::stack::push(L, metatable);
  lua_setmetatable(L, -2);
  return 1;
}

// 会 yield 的函数保持 raw lua_CFunction：Lua 5.5 在 yield 后直接把恢复值
// 当作该 C 函数的返回值，不能经过 sol2 的 lambda trampoline。
int lua_pending_await(lua_State *L) {
  PendingPtr *slot = pending_at(L, 1);
  if (slot == nullptr || !*slot) {
    return reject(L, "internal", "无效的请求句柄");
  }
  PendingPtr pending = *slot;
  if (!pending->mark_awaiting()) {
    return reject(L, "invalid_request", "该请求已在等待中");
  }
  int count = 0;
  if (pending->executor()) {
    count = pending->executor()->await(pending);
  }
  if (count == 0 && pending->ready()) {
    count = pending->push_results(sol::state_view(L));
  }
  pending->clear_awaiting();
  if (count == 0) {
    return reject(L, "internal", "无法等待请求");
  }
  return count;
}

// 只读写 userdata 句柄；由 metatable 直接注册为 raw 方法。
int lua_pending_cancel(lua_State *L) {
  PendingPtr *slot = pending_at(L, 1);
  if (slot != nullptr && *slot) {
    (*slot)->cancel();
  }
  return 0;
}

// __gc 元方法：Lua 5.5 在回收时直接调用，保留 raw 实现以精确控制
// shared_ptr 的析构与请求取消顺序。
int lua_pending_gc(lua_State *L) {
  PendingPtr *slot = pending_at(L, 1);
  if (slot != nullptr) {
    if (*slot) {
      (*slot)->cancel();
    }
    std::destroy_at(slot);
  }
  return 0;
}

void ensure_pending_metatable(sol::state_view view) {
  sol::table registry = view.registry();
  const sol::object existing = registry.get<sol::object>(kPendingMeta);
  if (existing.get_type() == sol::type::table) {
    return;
  }
  sol::table metatable = view.create_table();
  metatable["await"] = &lua_pending_await;
  metatable["cancel"] = &lua_pending_cancel;
  metatable["__index"] = metatable;
  metatable["__gc"] = &lua_pending_gc;
  metatable["__metatable"] = std::string(kPendingMeta);
  registry[kPendingMeta] = metatable;
}

bool is_redirect_status(long status) {
  return status == 301 || status == 302 || status == 303 || status == 307 ||
         status == 308;
}

PendingRequest::Response make_response(const http_client::Response &response,
                                       const std::string &final_url) {
  PendingRequest::Response out;
  out.status = response.status;
  out.body = response.body;
  out.final_url = final_url;
  for (const auto &entry : response.headers) {
    out.headers[lower_ascii(entry.first)] = entry.second;
  }
  return out;
}

} // namespace

struct HttpModule::Impl {
  struct PluginState : std::enable_shared_from_this<PluginState> {
    Impl *owner = nullptr;
    std::string plugin_id;
    std::shared_ptr<PluginExecutor> executor;
    std::mutex mutex;
    bool closed = false;
    std::size_t inflight = 0;
    std::vector<std::weak_ptr<PendingRequest>> requests;
  };

  explicit Impl(Options options)
      : options_(std::move(options)),
        pool_(options_.worker_threads) {}

  ~Impl() {
    close();
  }

  Status install(const PluginModuleContext &ctx) {
    sol::table host = ctx.host_table;
    if (!host.valid() || !ctx.executor) {
      return Status::failure(
          Error::make(ErrorCode::Internal, "无效的插件模块上下文"));
    }
    auto state = std::make_shared<PluginState>();
    state->owner = this;
    state->plugin_id = ctx.plugin_id;
    state->executor = ctx.executor;
    {
      std::lock_guard<std::mutex> lock(states_mutex_);
      if (states_.find(ctx.plugin_id) != states_.end()) {
        return Status::failure(
            Error::make(ErrorCode::Internal, "该插件已安装 host.http"));
      }
      states_.emplace(ctx.plugin_id, state);
    }

    sol::state_view lua = ctx.lua;
    ensure_pending_metatable(lua);
    PluginState *raw = state.get();
    sol::table http = lua.create_table();
    http["request"] = [raw](sol::this_state ts,
                            sol::variadic_args args) -> sol::variadic_results {
      return lua_request(ts.lua_state(), raw, args);
    };
    host["http"] = http;
    return Status::success();
  }

  Status commit(const PluginModuleContext &) {
    return Status::success();
  }

  void discard(const PluginModuleContext &ctx) noexcept {
    try {
      std::shared_ptr<PluginState> state;
      {
        std::lock_guard<std::mutex> lock(states_mutex_);
        const auto it = states_.find(ctx.plugin_id);
        if (it == states_.end()) {
          return;
        }
        state = it->second;
      }
      cancel_state(*state);
    } catch (...) {
    }
  }

  void close() noexcept {
    try {
      std::vector<std::shared_ptr<PluginState>> states;
      {
        std::lock_guard<std::mutex> lock(states_mutex_);
        for (auto &entry : states_) {
          states.push_back(entry.second);
        }
        states_.clear();
      }
      for (auto &state : states) {
        cancel_state(*state);
      }
      pool_.stop();
    } catch (...) {
    }
  }

  void execute(PendingPtr pending, PendingRequest::Request request) {
    const std::int64_t deadline = steady_now_ms() + request.timeout_ms;
    std::string current_url = request.url;
    std::string method = request.method;
    std::string body = request.body;
    int redirects = 0;

    for (;;) {
      if (pending->is_cancelled()) {
        return;
      }
      http_client::Url parsed;
      if (!http_client::isHttpUrl(current_url) ||
          !http_client::parseUrl(current_url, parsed) || parsed.host.empty()) {
        pending->fail({"invalid_request", "URL 无效", false});
        return;
      }
      const std::int64_t remaining = deadline - steady_now_ms();
      if (remaining <= 0) {
        pending->fail({"timeout", "请求超时", true});
        return;
      }

      std::unique_ptr<http_client::HttpTransport> transport;
      try {
        if (options_.transport_factory) {
          transport = options_.transport_factory(parsed);
        } else {
          transport = std::make_unique<http_client::Client>(parsed);
        }
      } catch (...) {
        pending->fail({"internal", "创建 HTTP 传输失败", false});
        return;
      }
      if (!transport) {
        pending->fail({"internal", "创建 HTTP 传输失败", false});
        return;
      }

      http_client::Response response;
      try {
        response = transport->request(
            method, parsed.path, request.headers, body,
            [pending]() { return pending->is_cancelled(); }, remaining);
      } catch (...) {
        pending->fail({"internal", "HTTP 请求异常", false});
        return;
      }
      if (pending->is_cancelled()) {
        return;
      }
      if (response.transport_error != http_client::TransportError::None) {
        switch (response.transport_error) {
        case http_client::TransportError::Timeout:
          pending->fail({"timeout", "请求超时", true});
          break;
        case http_client::TransportError::Cancelled:
          pending->fail({"cancelled", "请求已取消", false});
          break;
        case http_client::TransportError::Dns:
          pending->fail({"provider_unavailable", "DNS 解析失败", true});
          break;
        case http_client::TransportError::Connect:
          pending->fail({"provider_unavailable", "连接失败", true});
          break;
        case http_client::TransportError::Tls:
          pending->fail({"provider_unavailable", "TLS 握手失败", true});
          break;
        case http_client::TransportError::Other:
        case http_client::TransportError::None:
        default:
          pending->fail({"provider_unavailable", "HTTP 请求失败", true});
          break;
        }
        return;
      }
      if (response.status == 0) {
        if (steady_now_ms() >= deadline) {
          pending->fail({"timeout", "请求超时", true});
        } else {
          pending->fail({"provider_unavailable", "HTTP 请求失败", true});
        }
        return;
      }

      if (is_redirect_status(response.status)) {
        bool has_location = false;
        std::string location;
        for (const auto &entry : response.headers) {
          if (lower_ascii(entry.first) == "location") {
            location = entry.second;
            has_location = true;
          }
        }
        if (!has_location) {
          pending->complete(make_response(response, current_url));
          return;
        }
        if (redirects >= kMaxRedirects) {
          pending->fail(
              {"provider_unavailable", "重定向次数超过 5 次", false});
          return;
        }
        std::string next_url;
        if (!detail::resolve_redirect(parsed, location, next_url)) {
          pending->fail({"provider_unavailable",
                         "重定向地址无效或协议不受支持", false});
          return;
        }
        ++redirects;
        if ((response.status == 301 || response.status == 302 ||
             response.status == 303) &&
            method == "POST") {
          method = "GET";
          body.clear();
        }
        current_url = next_url;
        continue;
      }

      pending->complete(make_response(response, current_url));
      return;
    }
  }

  void cancel_state(PluginState &state) noexcept {
    std::vector<PendingPtr> to_cancel;
    {
      std::lock_guard<std::mutex> lock(state.mutex);
      state.closed = true;
      for (auto &weak : state.requests) {
        if (auto pending = weak.lock()) {
          to_cancel.push_back(std::move(pending));
        }
      }
      state.requests.clear();
    }
    for (auto &pending : to_cancel) {
      pending->cancel();
    }
  }

  static sol::variadic_results reject_view(sol::state_view view,
                                           const char *code,
                                           const std::string &message,
                                           bool retryable = false) {
    sol::variadic_results out;
    out.push_back(sol::object(view.lua_state(), sol::lua_nil));
    sol::table error = view.create_table(0, 3);
    error["code"] = std::string(code);
    error["message"] = message;
    error["retryable"] = retryable;
    out.push_back(error);
    return out;
  }

  static sol::variadic_results request_handle(lua_State *L,
                                              PendingPtr pending) {
    push_handle(L, std::move(pending));
    sol::variadic_results out;
    out.push_back(sol::stack::pop<sol::object>(L));
    return out;
  }

  static sol::variadic_results lua_request(lua_State *L, PluginState *raw,
                                           sol::variadic_args args) {
    sol::state_view view(L);
    if (raw == nullptr) {
      return reject_view(view, "internal", "缺少插件状态");
    }
    if (args.size() < 1) {
      return reject_view(view, "invalid_request",
                         "http.request 需要一个表参数");
    }
    const sol::object arg0 = args[0];
    if (arg0.get_type() != sol::type::table) {
      return reject_view(view, "invalid_request",
                         "http.request 需要一个表参数");
    }
    const sol::table spec = arg0.as<sol::table>();

    PendingRequest::Request request;

    const sol::object method_obj = spec.get<sol::object>("method");
    if (method_obj.get_type() == sol::type::lua_nil) {
      request.method = "GET";
    } else if (method_obj.get_type() == sol::type::string) {
      request.method = method_obj.as<std::string>();
    } else {
      return reject_view(view, "invalid_request", "method 必须是字符串");
    }
    if (!valid_token(request.method)) {
      return reject_view(view, "invalid_request", "method 非法");
    }

    const sol::object url_obj = spec.get<sol::object>("url");
    if (url_obj.get_type() != sol::type::string) {
      return reject_view(view, "invalid_request", "url 必须是字符串");
    }
    request.url = url_obj.as<std::string>();
    if (request.url.empty() || has_disallowed_url_char(request.url)) {
      return reject_view(view, "invalid_request", "url 非法");
    }
    {
      http_client::Url parsed;
      if (!http_client::isHttpUrl(request.url) ||
          !http_client::parseUrl(request.url, parsed) ||
          parsed.host.empty()) {
        return reject_view(view, "invalid_request",
                      "url 必须是有效的 http/https URL");
      }
    }

    const sol::object headers_obj = spec.get<sol::object>("headers");
    if (headers_obj.get_type() == sol::type::lua_nil) {
      // 未提供请求头。
    } else if (headers_obj.get_type() != sol::type::table) {
      return reject_view(view, "invalid_request", "headers 必须是表");
    } else {
      const sol::table headers = headers_obj.as<sol::table>();
      for (const auto &entry : headers) {
        const sol::object &key_obj = entry.first;
        const sol::object &value_obj = entry.second;
        if (key_obj.get_type() != sol::type::string ||
            value_obj.get_type() != sol::type::string) {
          return reject_view(view, "invalid_request",
                        "headers 的键和值必须是字符串");
        }
        const std::string key = key_obj.as<std::string>();
        const std::string value = value_obj.as<std::string>();
        if (!valid_token(key)) {
          return reject_view(view, "invalid_request", "请求头名称非法");
        }
        if (contains_crlf(value)) {
          return reject_view(view, "invalid_request", "请求头值不能包含换行");
        }
        request.headers.push_back(key + ": " + value);
      }
    }

    const sol::object body_obj = spec.get<sol::object>("body");
    if (body_obj.get_type() == sol::type::lua_nil) {
      // 无请求体。
    } else if (body_obj.get_type() == sol::type::string) {
      request.body = body_obj.as<std::string>();
    } else {
      return reject_view(view, "invalid_request", "body 必须是字符串");
    }

    const sol::object timeout_obj = spec.get<sol::object>("timeout_ms");
    if (timeout_obj.get_type() == sol::type::lua_nil) {
      request.timeout_ms = 10000;
    } else if (!sol::utility::is_integer(timeout_obj)) {
      return reject_view(view, "invalid_request", "timeout_ms 必须是正整数");
    } else {
      const lua_Integer timeout = timeout_obj.as<lua_Integer>();
      if (timeout <= 0) {
        return reject_view(view, "invalid_request", "timeout_ms 必须是正整数");
      }
      request.timeout_ms = static_cast<std::int64_t>(timeout);
    }

    std::shared_ptr<PluginState> state;
    try {
      state = raw->shared_from_this();
    } catch (...) {
      return reject_view(view, "internal", "插件状态已失效");
    }

    bool accepted = false;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      const bool closed =
          state->closed || !state->executor || !state->executor->alive();
      if (!closed) {
        if (state->inflight >=
            state->owner->options_.max_pending_per_plugin) {
          return reject_view(view, "rate_limited", "未完成的 HTTP 请求过多", true);
        }
        ++state->inflight;
        accepted = true;
      }
    }

    if (!accepted) {
      auto pending = std::make_shared<PendingRequest>(state->executor, nullptr);
      pending->cancel();
      return request_handle(L, std::move(pending));
    }

    std::weak_ptr<PluginState> weak_state = state;
    auto on_finish = [weak_state]() {
      if (auto locked = weak_state.lock()) {
        std::lock_guard<std::mutex> lock(locked->mutex);
        if (locked->inflight > 0) {
          --locked->inflight;
        }
      }
    };
    PendingPtr pending;
    try {
      pending =
          std::make_shared<PendingRequest>(state->executor, std::move(on_finish));
    } catch (...) {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->inflight > 0) {
        --state->inflight;
      }
      return reject_view(view, "internal", "创建请求失败");
    }
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      state->requests.erase(
          std::remove_if(state->requests.begin(), state->requests.end(),
                         [](const std::weak_ptr<PendingRequest> &weak) {
                           return weak.expired();
                         }),
          state->requests.end());
      state->requests.push_back(pending);
    }

    bool submitted = false;
    try {
      Impl *owner = state->owner;
      submitted = owner->pool_.submit(
          [owner, pending, request = std::move(request)]() mutable {
            owner->execute(std::move(pending), std::move(request));
          });
    } catch (...) {
      submitted = false;
    }
    if (!submitted) {
      pending->cancel();
    }
    state->executor->track(pending);
    return request_handle(L, std::move(pending));
  }

  Options options_;
  HttpWorkerPool pool_;
  std::mutex states_mutex_;
  std::map<std::string, std::shared_ptr<PluginState>> states_;
};

HttpModule::HttpModule() : HttpModule(Options()) {}

HttpModule::HttpModule(Options options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

HttpModule::~HttpModule() {
  if (impl_) {
    impl_->close();
  }
}

Status HttpModule::install(const PluginModuleContext &ctx) {
  return impl_->install(ctx);
}

Status HttpModule::commit(const PluginModuleContext &ctx) {
  return impl_->commit(ctx);
}

void HttpModule::discard(const PluginModuleContext &ctx) noexcept {
  impl_->discard(ctx);
}

void HttpModule::close() noexcept {
  impl_->close();
}

} // namespace musicd::plugin
