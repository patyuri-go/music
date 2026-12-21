#ifndef PLUGIN_WEB_STATIC_HANDLER_H
#define PLUGIN_WEB_STATIC_HANDLER_H

#include "plugin/web/web_module.h"

#include <filesystem>
#include <string>

namespace musicd::plugin::detail {

// 校验并规范化注册的静态目录；成功时 canonical_root 为插件根内的真实目录。
bool validate_static_directory(const std::filesystem::path &plugin_root,
                               const std::string &dir,
                               std::filesystem::path &canonical_root,
                               std::string &error);

// 在已提交的静态根内解析 tail 并生成响应：成功 200，非法/缺失/目录 404。
// 方法限制由调用方处理。
WebModule::HttpResponse serve_static(const std::filesystem::path &root,
                                     const std::string &tail, bool head);

} // namespace musicd::plugin::detail

#endif // PLUGIN_WEB_STATIC_HANDLER_H
