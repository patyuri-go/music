#ifndef PLUGIN_WEB_WEB_INTERNAL_H
#define PLUGIN_WEB_WEB_INTERNAL_H

#include "core/error.h"
#include "core/request_cancel.h"
#include "plugin/web/web_module.h"

#include <json/json.h>
#include <sol/sol.hpp>

#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace musicd::plugin::detail {

enum class PluginStage { Pending, Committed, Discarded };

struct ActionEntry {
  int lua_ref = LUA_NOREF;
};

// 发布后不可变；请求线程只读，不需要插件状态锁。
struct CommittedState {
  std::shared_ptr<PluginExecutor> executor;
  std::optional<std::filesystem::path> static_root;
  std::map<std::string, ActionEntry> actions;
};

struct PluginState {
  mutable std::mutex mutex;
  std::string plugin_id;
  std::filesystem::path plugin_root;
  std::shared_ptr<PluginExecutor> executor;
  PluginStage stage = PluginStage::Pending;
  bool closed = false;
  std::string fatal_error;
  std::optional<std::filesystem::path> pending_static;
  std::map<std::string, ActionEntry> pending_actions;
  std::shared_ptr<CommittedState> committed;
};

// 统一错误信封，字段与 protocol::error_response 保持一致。
WebModule::HttpResponse make_error_response(const Error &error);
WebModule::HttpResponse
make_error_response(ErrorCode code, std::string message, bool retryable = false,
                    std::optional<std::int64_t> retry_after = std::nullopt);
WebModule::HttpResponse make_method_not_allowed();

std::string upper_method(const std::string &method);

} // namespace musicd::plugin::detail

#endif // PLUGIN_WEB_WEB_INTERNAL_H
