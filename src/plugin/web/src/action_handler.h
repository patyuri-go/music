#ifndef PLUGIN_WEB_ACTION_HANDLER_H
#define PLUGIN_WEB_ACTION_HANDLER_H

#include "plugin/web/web_module.h"
#include "web_internal.h"

#include <json/json.h>

#include <memory>
#include <string>

namespace musicd::plugin::detail {

struct ActionPoolTask;

// action 路径必须是前导 '/' 的字面量分段路径。
bool validate_action_path(const std::string &path, std::string &error);

// 校验并解析请求体：空体 => {}；超过 1 MiB/非法 JSON/过深 => false。
bool parse_action_body(const std::string &body, Json::Value &out,
                       std::string &error);

// 构造一次 action 执行任务；真正 Lua 调用发生在任务 run() 中。
std::shared_ptr<ActionPoolTask>
make_action_task(std::shared_ptr<CommittedState> committed,
                 std::string plugin_id, int handler_ref, Json::Value input,
                 std::shared_ptr<RequestCancel> cancel,
                 WebModule::Responder responder);

} // namespace musicd::plugin::detail

#endif // PLUGIN_WEB_ACTION_HANDLER_H
