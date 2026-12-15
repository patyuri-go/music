#ifndef PLUGIN_HTTP_URL_RESOLVE_H
#define PLUGIN_HTTP_URL_RESOLVE_H

#include "net/http_client.h"

#include <string>

namespace musicd::plugin::detail {

// 把 3xx 响应的 Location 解析为新的 http/https 绝对 URL。
// 支持绝对 URL、协议相对（//host/...）、绝对路径与相对路径；
// 非 http/https 或明显非法时返回 false。fragment 会被去掉。
bool resolve_redirect(const http_client::Url &base,
                      const std::string &location, std::string &out_url);

} // namespace musicd::plugin::detail

#endif // PLUGIN_HTTP_URL_RESOLVE_H
