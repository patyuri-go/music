#ifndef PLUGIN_JSON_CONVERT_H
#define PLUGIN_JSON_CONVERT_H

#include <json/json.h>
#include <sol/sol.hpp>

#include <string>
#include <unordered_set>

namespace musicd::plugin::json_convert {

// JSON ↔ Lua 表转换的嵌套深度上限（根为 0）。
constexpr int kMaxJsonDepth = 128;

// 把栈上 index 的值按 Lua tostring 规则转成字符串（可能触发 __tostring）。
std::string tostring_at(lua_State *L, int index);

// Json::Value -> Lua 值。失败时写入 error 并返回 nil。
sol::object json_to_lua(sol::state_view view, const Json::Value &value,
                        int depth, std::string &error);

// Lua 值 -> Json::Value。seen 用于检测循环引用；失败时写入 error 并返回 false。
bool lua_to_json(const sol::object &value, Json::Value &out, int depth,
                 std::unordered_set<const void *> &seen, std::string &error);

// 校验 Json::Value 嵌套深度不超过 kMaxJsonDepth。
bool json_depth_within_limit(const Json::Value &value, int depth = 0);

} // namespace musicd::plugin::json_convert

#endif // PLUGIN_JSON_CONVERT_H
