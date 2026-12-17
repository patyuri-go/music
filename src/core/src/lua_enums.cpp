#include "core/lua_enums.h"

#include "core/error.h"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <cstddef>
#include <cstring>
#include <string_view>

namespace musicd {
namespace {

constexpr const char *kReadonlyMarker = "musicd.read-only-enum";

bool is_readonly_table(lua_State *L, int index) {
  index = lua_absindex(L, index);
  if (!lua_istable(L, index)) {
    return false;
  }
  if (lua_getmetatable(L, index) == 0) {
    return false;
  }
  lua_getfield(L, -1, "__metatable");
  const bool readonly =
      lua_isstring(L, -1) != 0 &&
      std::strcmp(lua_tostring(L, -1), kReadonlyMarker) == 0;
  lua_pop(L, 2);
  return readonly;
}

int readonly_newindex(lua_State *L) {
  return luaL_error(L, "host.enums 是只读表，不能修改字段");
}

int readonly_next(lua_State *L) {
  lua_settop(L, 2);
  if (lua_next(L, 1) == 0) {
    return 0;
  }
  return 2;
}

int readonly_pairs(lua_State *L) {
  lua_settop(L, 1);
  if (lua_getmetatable(L, 1) == 0) {
    return luaL_error(L, "只读枚举表缺少元表");
  }
  lua_getfield(L, -1, "__index");
  lua_remove(L, -2);
  lua_pushcfunction(L, readonly_next);
  lua_insert(L, -2);
  lua_pushnil(L);
  return 3;
}

int guarded_rawset(lua_State *L) {
  luaL_checktype(L, 1, LUA_TTABLE);
  luaL_checkany(L, 2);
  if (is_readonly_table(L, 1)) {
    return luaL_error(L, "不能通过 rawset 修改只读枚举表");
  }
  lua_settop(L, 3);
  lua_rawset(L, 1);
  return 1;
}

// 读取已有 host.enums 的底层字段表。只读代理把真实数据保存在元表的
// __index 上；普通表则直接使用自身。返回时栈顶为字段表，失败返回 false。
bool push_entries_table(lua_State *L, int index) {
  index = lua_absindex(L, index);
  if (!lua_istable(L, index)) {
    return false;
  }
  if (!is_readonly_table(L, index)) {
    lua_pushvalue(L, index);
    return true;
  }
  if (lua_getmetatable(L, index) == 0) {
    return false;
  }
  lua_getfield(L, -1, "__index");
  lua_remove(L, -2);
  if (!lua_istable(L, -1)) {
    lua_pop(L, 1);
    return false;
  }
  return true;
}

void copy_entries(lua_State *L, int source, int target) {
  source = lua_absindex(L, source);
  target = lua_absindex(L, target);
  lua_pushnil(L);
  while (lua_next(L, source) != 0) {
    lua_pushvalue(L, -2);
    lua_pushvalue(L, -2);
    lua_rawset(L, target);
    lua_pop(L, 1);
  }
}

// 在栈顶压入只读代理表；entries 为真实字段表。
void push_readonly_proxy(lua_State *L, int entries) {
  entries = lua_absindex(L, entries);
  lua_createtable(L, 0, 0);
  const int proxy = lua_gettop(L);

  lua_createtable(L, 0, 4);
  lua_pushvalue(L, entries);
  lua_setfield(L, -2, "__index");
  lua_pushcfunction(L, readonly_newindex);
  lua_setfield(L, -2, "__newindex");
  lua_pushcfunction(L, readonly_pairs);
  lua_setfield(L, -2, "__pairs");
  lua_pushstring(L, kReadonlyMarker);
  lua_setfield(L, -2, "__metatable");
  lua_setmetatable(L, proxy);
}

void push_enum_table(lua_State *L, const LuaEnumItem *items, std::size_t count) {
  lua_createtable(L, 0, static_cast<int>(count));
  const int entries = lua_gettop(L);
  for (std::size_t i = 0; i < count; ++i) {
    lua_pushstring(L, items[i].key);
    lua_pushstring(L, items[i].value);
    lua_rawset(L, entries);
  }
  push_readonly_proxy(L, entries);
  lua_remove(L, entries);
}

#define MUSICD_LUA_ENUM_ITEM(name, wire) {wire, wire},
constexpr LuaEnumItem kErrorCodeItems[] = {
    MUSICD_ERROR_CODE_TABLE(MUSICD_LUA_ENUM_ITEM)};
constexpr LuaEnumItem kRestrictionCodeItems[] = {
    MUSICD_RESTRICTION_CODE_TABLE(MUSICD_LUA_ENUM_ITEM)};
#undef MUSICD_LUA_ENUM_ITEM

constexpr LuaEnumTable kCoreEnums[] = {
    {"error_code", kErrorCodeItems,
     sizeof(kErrorCodeItems) / sizeof(kErrorCodeItems[0])},
    {"restriction_code", kRestrictionCodeItems,
     sizeof(kRestrictionCodeItems) / sizeof(kRestrictionCodeItems[0])},
};

} // namespace

void install_lua_readonly_guard(lua_State *L) {
  lua_pushcfunction(L, guarded_rawset);
  lua_setglobal(L, "rawset");
}

void inject_lua_enums(lua_State *L, int host_index,
                      const LuaEnumTable *tables, std::size_t count) {
  install_lua_readonly_guard(L);
  const int host = lua_absindex(L, host_index);

  lua_createtable(L, 0, static_cast<int>(count));
  const int entries = lua_gettop(L);

  lua_getfield(L, host, "enums");
  if (lua_istable(L, -1)) {
    const int existing = lua_gettop(L);
    if (push_entries_table(L, existing)) {
      copy_entries(L, -1, entries);
      lua_pop(L, 1);
    }
  }
  lua_pop(L, 1);

  for (std::size_t i = 0; i < count; ++i) {
    push_enum_table(L, tables[i].items, tables[i].count);
    lua_pushstring(L, tables[i].name);
    lua_insert(L, -2);
    lua_rawset(L, entries);
  }

  push_readonly_proxy(L, entries);
  lua_remove(L, entries);
  lua_setfield(L, host, "enums");
}

void inject_core_lua_enums(lua_State *L, int host_index) {
  inject_lua_enums(L, host_index, kCoreEnums,
                   sizeof(kCoreEnums) / sizeof(kCoreEnums[0]));
}

} // namespace musicd
