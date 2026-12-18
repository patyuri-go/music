#ifndef NET_CURL_GLOBAL_H
#define NET_CURL_GLOBAL_H

#include <curl/curl.h>

#include <mutex>

namespace http_client::detail {

// curl_global_init 只允许进程内安全执行一次；所有直接使用 libcurl 的
// 翻译单元共用同一份 once_flag。
inline void ensure_curl_global_init() {
  static std::once_flag once;
  std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

} // namespace http_client::detail

#endif // NET_CURL_GLOBAL_H
