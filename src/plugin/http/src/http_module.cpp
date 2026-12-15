#include "plugin/http/http_module.h"

#include "plugin/http/pending_request.h"
#include "url_resolve.h"
#include "worker_pool.h"

#include <lua.hpp>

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

void push_error_table(lua_State *L, const char *code, const std::string &message,
                      bool retryable) {
  lua_createtable(L, 0, 3);
  lua_pushstring(L, code);
  lua_setfield(L, -2, "code");
  lua_pushlstring(L, message.data(), message.size());
  lua_setfield(L, -2, "message");
  lua_pushboolean(L, retryable ? 1 : 0);
  lua_setfield(L, -2, "retryable");
}

// 清空当前 C 函数栈并返回 nil, err。
int reject(lua_State *L, const char *code, const std::string &message,
           bool retryable = false) {
  lua_settop(L, 0);
  lua_pushnil(L);
  push_error_table(L, code, message, retryable);
  return 2;
}

using PendingPtr = std::shared_ptr<PendingRequest>;

PendingPtr *pending_at(lua_State *L, int index) {
  void *memory = luaL_testudata(L, index, kPendingMeta);
  if (memory == nullptr) {
    return nullptr;
  }
  return static_cast<PendingPtr *>(memory);
}

int push_handle(lua_State *L, PendingPtr pending) {
  void *memory = lua_newuserdatauv(L, sizeof(PendingPtr), 0);
  new (memory) PendingPtr(std::move(pending));
  luaL_getmetatable(L, kPendingMeta);
  lua_setmetatable(L, -2);
  return 1;
}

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
    count = pending->push_results(L);
  }
  pending->clear_awaiting();
  if (count == 0) {
    return reject(L, "internal", "无法等待请求");
  }
  return count;
}

int lua_pending_cancel(lua_State *L) {
  PendingPtr *slot = pending_at(L, 1);
  if (slot != nullptr && *slot) {
    (*slot)->cancel();
  }
  return 0;
}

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

void ensure_pending_metatable(lua_State *L) {
  if (luaL_newmetatable(L, kPendingMeta) != 0) {
    lua_pushcclosure(L, &lua_pending_await, 0);
    lua_setfield(L, -2, "await");
    lua_pushcclosure(L, &lua_pending_cancel, 0);
    lua_setfield(L, -2, "cancel");
    lua_pushvalue(L, -1);
    lua_setfield(L, -2, "__index");
    lua_pushcclosure(L, &lua_pending_gc, 0);
    lua_setfield(L, -2, "__gc");
    lua_pushstring(L, kPendingMeta);
    lua_setfield(L, -2, "__metatable");
  }
  lua_pop(L, 1);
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
    if (ctx.lua == nullptr || ctx.host_table_ref < 0 || !ctx.executor) {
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

    lua_State *L = ctx.lua;
    const int top = lua_gettop(L);
    lua_rawgeti(L, LUA_REGISTRYINDEX, ctx.host_table_ref);
    if (!lua_istable(L, -1)) {
      lua_settop(L, top);
      std::lock_guard<std::mutex> lock(states_mutex_);
      states_.erase(ctx.plugin_id);
      return Status::failure(
          Error::make(ErrorCode::Internal, "host 表无效"));
    }
    ensure_pending_metatable(L);
    lua_newtable(L);
    lua_pushlightuserdata(L, state.get());
    lua_pushcclosure(L, &Impl::lua_request, 1);
    lua_setfield(L, -2, "request");
    lua_setfield(L, -2, "http");
    lua_settop(L, top);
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

  static int lua_request(lua_State *L) {
    PluginState *raw =
        static_cast<PluginState *>(lua_touserdata(L, lua_upvalueindex(1)));
    if (raw == nullptr) {
      return reject(L, "internal", "缺少插件状态");
    }
    if (!lua_istable(L, 1)) {
      return reject(L, "invalid_request", "http.request 需要一个表参数");
    }

    PendingRequest::Request request;

    lua_getfield(L, 1, "method");
    if (lua_isnil(L, -1)) {
      request.method = "GET";
    } else if (lua_type(L, -1) == LUA_TSTRING) {
      std::size_t length = 0;
      const char *text = lua_tolstring(L, -1, &length);
      request.method.assign(text, length);
    } else {
      return reject(L, "invalid_request", "method 必须是字符串");
    }
    lua_pop(L, 1);
    if (!valid_token(request.method)) {
      return reject(L, "invalid_request", "method 非法");
    }

    lua_getfield(L, 1, "url");
    if (lua_type(L, -1) != LUA_TSTRING) {
      return reject(L, "invalid_request", "url 必须是字符串");
    }
    {
      std::size_t length = 0;
      const char *text = lua_tolstring(L, -1, &length);
      request.url.assign(text, length);
    }
    lua_pop(L, 1);
    if (request.url.empty() || has_disallowed_url_char(request.url)) {
      return reject(L, "invalid_request", "url 非法");
    }
    {
      http_client::Url parsed;
      if (!http_client::isHttpUrl(request.url) ||
          !http_client::parseUrl(request.url, parsed) ||
          parsed.host.empty()) {
        return reject(L, "invalid_request",
                      "url 必须是有效的 http/https URL");
      }
    }

    lua_getfield(L, 1, "headers");
    if (lua_isnil(L, -1)) {
      lua_pop(L, 1);
    } else if (!lua_istable(L, -1)) {
      return reject(L, "invalid_request", "headers 必须是表");
    } else {
      const int headers_index = lua_gettop(L);
      lua_pushnil(L);
      while (lua_next(L, headers_index) != 0) {
        if (lua_type(L, -2) != LUA_TSTRING ||
            lua_type(L, -1) != LUA_TSTRING) {
          return reject(L, "invalid_request",
                        "headers 的键和值必须是字符串");
        }
        std::size_t key_length = 0;
        const char *key_text = lua_tolstring(L, -2, &key_length);
        std::string key(key_text, key_length);
        std::size_t value_length = 0;
        const char *value_text = lua_tolstring(L, -1, &value_length);
        std::string value(value_text, value_length);
        if (!valid_token(key)) {
          return reject(L, "invalid_request", "请求头名称非法");
        }
        if (contains_crlf(value)) {
          return reject(L, "invalid_request", "请求头值不能包含换行");
        }
        request.headers.push_back(key + ": " + value);
        lua_pop(L, 1);
      }
      lua_pop(L, 1);
    }

    lua_getfield(L, 1, "body");
    if (lua_isnil(L, -1)) {
      lua_pop(L, 1);
    } else if (lua_type(L, -1) == LUA_TSTRING) {
      std::size_t length = 0;
      const char *text = lua_tolstring(L, -1, &length);
      request.body.assign(text, length);
      lua_pop(L, 1);
    } else {
      return reject(L, "invalid_request", "body 必须是字符串");
    }

    lua_getfield(L, 1, "timeout_ms");
    if (lua_isnil(L, -1)) {
      request.timeout_ms = 10000;
      lua_pop(L, 1);
    } else if (!lua_isinteger(L, -1)) {
      return reject(L, "invalid_request", "timeout_ms 必须是正整数");
    } else {
      const lua_Integer timeout = lua_tointeger(L, -1);
      lua_pop(L, 1);
      if (timeout <= 0) {
        return reject(L, "invalid_request", "timeout_ms 必须是正整数");
      }
      request.timeout_ms = static_cast<std::int64_t>(timeout);
    }

    std::shared_ptr<PluginState> state;
    try {
      state = raw->shared_from_this();
    } catch (...) {
      return reject(L, "internal", "插件状态已失效");
    }

    bool accepted = false;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      const bool closed =
          state->closed || !state->executor || !state->executor->alive();
      if (!closed) {
        if (state->inflight >=
            state->owner->options_.max_pending_per_plugin) {
          return reject(L, "rate_limited", "未完成的 HTTP 请求过多", true);
        }
        ++state->inflight;
        accepted = true;
      }
    }

    if (!accepted) {
      auto pending = std::make_shared<PendingRequest>(state->executor, nullptr);
      pending->cancel();
      return push_handle(L, std::move(pending));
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
      return reject(L, "internal", "创建请求失败");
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
    return push_handle(L, std::move(pending));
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
