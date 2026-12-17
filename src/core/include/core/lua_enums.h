#ifndef CORE_LUA_ENUMS_H
#define CORE_LUA_ENUMS_H

#include <cstddef>

struct lua_State;

namespace musicd {

// 一个枚举条目的 Lua 字段名与线上字符串。两者当前相同，但保留字段
// 是为了让 X-macro 表同时表达“成员名”和“线上值”两件事。
struct LuaEnumItem {
  const char *key;
  const char *value;
};

struct LuaEnumTable {
  const char *name;
  const LuaEnumItem *items;
  std::size_t count;
};

// 向 host 表注入/合并只读枚举表：
// - host.enums 不存在时新建；已存在时保留旧条目并覆盖同名枚举；
// - 每个枚举表与 host.enums 本身都是空表代理，通过受保护的元表读取；
// - 外层 Lua 无法通过普通赋值、setmetatable 或 rawset 修改。
//
// host_index 是 host 表在 Lua 栈上的索引。
void inject_lua_enums(lua_State *L, int host_index,
                      const LuaEnumTable *tables, std::size_t count);

// core 自己的两个枚举：ErrorCode / RestrictionCode。
// 由 plugin_host 创建 host 表时调用，不依赖 media 组件。
void inject_core_lua_enums(lua_State *L, int host_index);

// 安装受保护的全局 rawset：普通表仍按原语义工作，只读枚举表拒绝写入。
// 可重复调用。
void install_lua_readonly_guard(lua_State *L);

} // namespace musicd

#endif // CORE_LUA_ENUMS_H
