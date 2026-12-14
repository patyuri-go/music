// Lua/sol2 已接入构建，但宿主实现尚未接线。
// 这个翻译单元让 plugin 成为真实静态库，链接依赖（Lua、sol2）随组件生效；
// 实现落地时可在这里拆出 PluginHost / LuaLibrary。
#include "plugin/plugin_host.h"
