#include "plugin/json_convert.h"

#include <sol/utility/is_integer.hpp>

#include <utility>

namespace musicd::plugin::json_convert {

std::string tostring_at(lua_State *L, int index) {
  std::size_t length = 0;
  const char *text = luaL_tolstring(L, index, &length);
  std::string out = text != nullptr ? std::string(text, length) : std::string();
  lua_pop(L, 1);
  return out;
}

namespace {

std::string tostring_object(lua_State *L, const sol::object &value) {
  sol::stack::push(L, value);
  const std::string out = tostring_at(L, -1);
  sol::stack::pop<sol::object>(L);
  return out;
}

bool json_depth_within_limit_impl(const Json::Value &value, int depth) {
  if (depth > kMaxJsonDepth) {
    return false;
  }
  if (value.isArray() || value.isObject()) {
    if (value.isArray()) {
      for (Json::ArrayIndex i = 0; i < value.size(); ++i) {
        if (!json_depth_within_limit_impl(value[i], depth + 1)) {
          return false;
        }
      }
    } else {
      for (const auto &name : value.getMemberNames()) {
        if (!json_depth_within_limit_impl(value[name], depth + 1)) {
          return false;
        }
      }
    }
  }
  return true;
}

} // namespace

bool json_depth_within_limit(const Json::Value &value, int depth) {
  return json_depth_within_limit_impl(value, depth);
}

sol::object json_to_lua(sol::state_view view, const Json::Value &value,
                        int depth, std::string &error) {
  lua_State *L = view.lua_state();
  if (depth > kMaxJsonDepth) {
    error = "JSON 嵌套层级过深";
    return sol::object(L, sol::lua_nil);
  }
  switch (value.type()) {
  case Json::nullValue:
    return sol::object(L, sol::lua_nil);
  case Json::booleanValue:
    return sol::make_object(L, value.asBool());
  case Json::intValue:
    return sol::make_object(L, static_cast<lua_Integer>(value.asInt64()));
  case Json::uintValue: {
    const auto number = value.asUInt64();
    if (number <= static_cast<Json::UInt64>(LUA_MAXINTEGER)) {
      return sol::make_object(L, static_cast<lua_Integer>(number));
    }
    return sol::make_object(L, static_cast<double>(number));
  }
  case Json::realValue:
    return sol::make_object(L, value.asDouble());
  case Json::stringValue:
    return sol::make_object(L, value.asString());
  case Json::arrayValue: {
    const auto size = value.size();
    sol::table table = view.create_table(static_cast<int>(size), 0);
    for (Json::ArrayIndex i = 0; i < size; ++i) {
      const sol::object item = json_to_lua(view, value[i], depth + 1, error);
      if (!error.empty()) {
        return sol::object(L, sol::lua_nil);
      }
      table[static_cast<lua_Integer>(i) + 1] = item;
    }
    return table;
  }
  case Json::objectValue: {
    const auto names = value.getMemberNames();
    sol::table table = view.create_table(0, static_cast<int>(names.size()));
    for (const auto &name : names) {
      const sol::object item = json_to_lua(view, value[name], depth + 1, error);
      if (!error.empty()) {
        return sol::object(L, sol::lua_nil);
      }
      table[name] = item;
    }
    return table;
  }
  }
  error = "未知的 JSON 类型";
  return sol::object(L, sol::lua_nil);
}

bool lua_to_json(const sol::object &value, Json::Value &out, int depth,
                 std::unordered_set<const void *> &seen, std::string &error) {
  if (depth > kMaxJsonDepth) {
    error = "Lua 表嵌套层级过深";
    return false;
  }
  switch (value.get_type()) {
  case sol::type::lua_nil:
    out = Json::Value();
    return true;
  case sol::type::boolean:
    out = Json::Value(value.as<bool>());
    return true;
  case sol::type::number:
    if (sol::utility::is_integer(value)) {
      out = Json::Value(static_cast<Json::Int64>(value.as<lua_Integer>()));
    } else {
      out = Json::Value(static_cast<double>(value.as<double>()));
    }
    return true;
  case sol::type::string:
    out = Json::Value(value.as<std::string>());
    return true;
  case sol::type::table: {
    const void *identity = value.pointer();
    if (!seen.insert(identity).second) {
      error = "Lua 表存在循环引用";
      return false;
    }
    const sol::table table = value.as<sol::table>();

    bool all_integer_keys = true;
    lua_Integer count = 0;
    lua_Integer maximum = 0;
    for (const auto &entry : table) {
      const sol::object &key = entry.first;
      if (key.get_type() == sol::type::number &&
          sol::utility::is_integer(key)) {
        const lua_Integer number = key.as<lua_Integer>();
        if (number <= 0) {
          all_integer_keys = false;
        }
        ++count;
        if (number > maximum) {
          maximum = number;
        }
      } else {
        all_integer_keys = false;
      }
    }

    if (all_integer_keys && count == maximum && maximum > 0) {
      out = Json::Value(Json::arrayValue);
      for (lua_Integer i = 1; i <= maximum; ++i) {
        const sol::object item_object = table.get<sol::object>(i);
        Json::Value item;
        if (!lua_to_json(item_object, item, depth + 1, seen, error)) {
          seen.erase(identity);
          return false;
        }
        out.append(std::move(item));
      }
    } else {
      out = Json::Value(Json::objectValue);
      for (const auto &entry : table) {
        const sol::object &key = entry.first;
        std::string key_name;
        if (key.get_type() == sol::type::string) {
          key_name = key.as<std::string>();
        } else if (key.get_type() == sol::type::number) {
          key_name = tostring_object(value.lua_state(), key);
        } else {
          error = "Lua 表的键必须是字符串或数字";
          seen.erase(identity);
          return false;
        }
        Json::Value item;
        if (!lua_to_json(entry.second, item, depth + 1, seen, error)) {
          seen.erase(identity);
          return false;
        }
        out[key_name] = std::move(item);
      }
    }
    seen.erase(identity);
    return true;
  }
  default:
    error = "Lua 值无法转换为 JSON";
    return false;
  }
}

} // namespace musicd::plugin::json_convert
