#include "action_handler.h"
#include "action_pool.h"

#include "core/json_util.h"
#include "plugin/json_convert.h"

#include <utility>
#include <vector>

namespace musicd::plugin::detail {
namespace {

constexpr std::size_t kMaxActionBodyBytes = 1024 * 1024;
constexpr std::size_t kMaxActionPathBytes = 1024;

bool is_bad_path_char(unsigned char c) {
  if (c < 0x20 || c == 0x7f || c == 0x20) {
    return true;
  }
  switch (c) {
  case '\\':
  case '?':
  case '#':
  case '*':
  case '{':
  case '}':
  case '<':
  case '>':
  case ':':
  case '%':
    return true;
  default:
    return false;
  }
}

struct ActionCallState {
  std::mutex mutex;
  bool done = false;
  WebModule::Responder responder;
};

// 恰好一次：先置 done，再在锁外回调；nullopt 表示客户端已断开，不写响应。
void finish(const std::shared_ptr<ActionCallState> &state,
            std::optional<WebModule::HttpResponse> response) {
  WebModule::Responder responder;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->done) {
      return;
    }
    state->done = true;
    responder = std::move(state->responder);
  }
  if (responder && response.has_value()) {
    responder(std::move(*response));
  }
}

bool is_nil(const sol::object &value) {
  return !value.valid() || value.get_type() == sol::type::lua_nil;
}

struct ActionOutcome {
  bool failed = false;
  Error error;
  Json::Value value;
};

WebModule::HttpResponse timeout_response() {
  return make_error_response(ErrorCode::Timeout, "插件 action 超时");
}

WebModule::HttpResponse cancelled_response() {
  return make_error_response(ErrorCode::Cancelled, "插件 action 已取消");
}

} // namespace

bool validate_action_path(const std::string &path, std::string &error) {
  error.clear();
  if (path.empty() || path.front() != '/') {
    error = "path 必须以 / 开头";
    return false;
  }
  if (path.size() > kMaxActionPathBytes) {
    error = "path 过长";
    return false;
  }
  if (path.size() > 1 && path.back() == '/') {
    error = "path 不能以 / 结尾";
    return false;
  }

  std::size_t start = 1;
  while (true) {
    const std::size_t slash = path.find('/', start);
    const std::size_t end = slash == std::string::npos ? path.size() : slash;
    if (end == start) {
      error = "path 不能包含空段";
      return false;
    }
    const std::string segment = path.substr(start, end - start);
    if (segment == "." || segment == "..") {
      error = "path 不能包含 . 或 ..";
      return false;
    }
    for (char raw : segment) {
      if (is_bad_path_char(static_cast<unsigned char>(raw))) {
        error = "path 包含不支持的字面量字符";
        return false;
      }
    }
    if (slash == std::string::npos) {
      break;
    }
    start = slash + 1;
  }
  return true;
}

bool parse_action_body(const std::string &body, Json::Value &out,
                       std::string &error) {
  error.clear();
  if (body.size() > kMaxActionBodyBytes) {
    error = "请求体超过 1 MiB";
    return false;
  }
  if (body.empty()) {
    out = Json::Value(Json::objectValue);
    return true;
  }
  std::optional<Json::Value> parsed = json_util::parse(body);
  if (!parsed.has_value()) {
    error = "请求体不是合法 JSON";
    return false;
  }
  if (!json_convert::json_depth_within_limit(*parsed, 0)) {
    error = "请求体 JSON 嵌套过深";
    return false;
  }
  out = std::move(*parsed);
  return true;
}

std::shared_ptr<ActionPoolTask>
make_action_task(std::shared_ptr<CommittedState> committed,
                 std::string plugin_id, int handler_ref, Json::Value input,
                 std::shared_ptr<RequestCancel> cancel,
                 WebModule::Responder responder) {
  auto state = std::make_shared<ActionCallState>();
  state->responder = std::move(responder);
  auto outcome = std::make_shared<ActionOutcome>();

  auto task = std::make_shared<ActionPoolTask>();
  task->plugin_id = std::move(plugin_id);
  task->cancel = cancel;

  task->run = [committed = std::move(committed), handler_ref,
               input = std::move(input), cancel, state, outcome]() {
    if (cancel && cancel->should_stop()) {
      if (cancel->reason() == StopReason::Deadline) {
        finish(state, timeout_response());
      } else {
        finish(state, std::nullopt);
      }
      return;
    }

    auto push_call = [committed, handler_ref, input,
                      cancel](sol::state_view view) -> int {
      lua_State *L = view.lua_state();
      lua_rawgeti(L, LUA_REGISTRYINDEX, handler_ref);
      if (!lua_isfunction(L, -1)) {
        lua_pop(L, 1);
        return -1;
      }
      std::string convert_error;
      sol::object lua_input =
          json_convert::json_to_lua(view, input, 0, convert_error);
      if (!convert_error.empty()) {
        lua_pop(L, 1);
        return -1;
      }
      sol::stack::push(view, lua_input);

      sol::table ctx = view.create_table();
      ctx.set_function("cancelled", [cancel]() {
        return cancel != nullptr && cancel->should_stop();
      });
      if (cancel && cancel->deadline().has_value()) {
        ctx["deadline_ms"] = static_cast<lua_Integer>(*cancel->deadline());
      } else {
        ctx["deadline_ms"] = sol::lua_nil;
      }
      sol::stack::push(view, ctx);
      return 2;
    };

    auto read_results = [outcome](sol::state_view view, int result_count,
                                  std::string &read_error) -> bool {
      const sol::object first = sol::stack::get<sol::object>(view, 1);
      if (result_count <= 0 || is_nil(first)) {
        if (result_count >= 2) {
          const sol::object second = sol::stack::get<sol::object>(view, 2);
          if (!is_nil(second)) {
            if (second.get_type() == sol::type::string) {
              outcome->failed = true;
              outcome->error =
                  Error::make(ErrorCode::Internal, second.as<std::string>());
              return true;
            }
            if (second.get_type() != sol::type::table) {
              read_error =
                  "错误信息必须是字符串或 {code, message, retryable} 表";
              return false;
            }
            const sol::table table = second.as<sol::table>();
            const sol::object code = table.get<sol::object>("code");
            const sol::object message = table.get<sol::object>("message");
            const sol::object retryable = table.get<sol::object>("retryable");
            std::string code_text = "internal";
            if (code.get_type() == sol::type::string) {
              const std::string candidate = code.as<std::string>();
              if (!candidate.empty()) {
                code_text = candidate;
              }
            }
            std::string message_text = code_text;
            if (message.get_type() == sol::type::string) {
              const std::string candidate = message.as<std::string>();
              if (!candidate.empty()) {
                message_text = candidate;
              }
            }
            Error error = Error::make(parse_error_code(code_text),
                                      std::move(message_text));
            if (retryable.get_type() == sol::type::boolean) {
              error.retryable = retryable.as<bool>();
            }
            outcome->failed = true;
            outcome->error = std::move(error);
            return true;
          }
        }
        outcome->value = Json::Value(Json::nullValue);
        return true;
      }

      std::unordered_set<const void *> seen;
      if (!json_convert::lua_to_json(first, outcome->value, 0, seen,
                                     read_error)) {
        return false;
      }
      return true;
    };

    auto should_stop = [cancel, executor = committed->executor]() {
      return (executor && !executor->alive()) ||
             (cancel && cancel->should_stop());
    };

    std::string call_error;
    LuaCallStatus status = LuaCallStatus::Error;
    try {
      status = committed->executor->call_lua(push_call, read_results,
                                             should_stop, call_error);
    } catch (const std::exception &exception) {
      call_error = exception.what();
      status = LuaCallStatus::Error;
    } catch (...) {
      call_error = "插件 action 执行异常";
      status = LuaCallStatus::Error;
    }

    if (status == LuaCallStatus::Ok) {
      if (outcome->failed) {
        finish(state, make_error_response(outcome->error));
        return;
      }
      Json::Value envelope(Json::objectValue);
      envelope["value"] = outcome->value;
      WebModule::HttpResponse response;
      response.status = 200;
      response.body = json_util::dump(envelope);
      finish(state, std::move(response));
      return;
    }

    if (cancel && cancel->should_stop()) {
      if (cancel->reason() == StopReason::Deadline) {
        finish(state, timeout_response());
      } else {
        finish(state, std::nullopt);
      }
      return;
    }

    if (status == LuaCallStatus::Stopped) {
      finish(state, cancelled_response());
      return;
    }

    finish(state,
           make_error_response(ErrorCode::Internal, call_error.empty()
                                                        ? "插件 action 执行失败"
                                                        : call_error));
  };

  task->abort = [cancel, state](bool plugin_closed) {
    if (plugin_closed) {
      finish(state, make_error_response(ErrorCode::Cancelled, "插件已关闭"));
      return;
    }
    if (cancel && cancel->should_stop()) {
      if (cancel->reason() == StopReason::Deadline) {
        finish(state, timeout_response());
      } else {
        finish(state, std::nullopt);
      }
      return;
    }
    finish(state, std::nullopt);
  };

  return task;
}

} // namespace musicd::plugin::detail
