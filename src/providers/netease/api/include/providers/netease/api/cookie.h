#ifndef API_API_ENHANCED_COOKIE_H
#define API_API_ENHANCED_COOKIE_H

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace api_enhanced {

// 解析请求侧 Cookie 头：`a=1; b=2`。空段、无 `=` 的段忽略；值可包含 `=`。
std::vector<std::pair<std::string, std::string>>
parse_cookie(std::string_view cookie);

// 解析一条 Set-Cookie：只取第一段 `name=value`，属性段忽略。
// 返回 false 表示这条没有可用的 name/value。
bool parse_set_cookie(std::string_view line, std::string &name,
                      std::string &value, bool &remove);

// 把多条 Set-Cookie 按 key 增量合并进 current。
// - 同名替换，新 key 追加到末尾；
// - value 为空或 Max-Age<=0 时删除该 key；
// - 保留 current 中未被触碰的 key 与原始顺序。
std::string merge_cookie(std::string_view current,
                         const std::vector<std::string> &set_cookie);

} // namespace api_enhanced

#endif // API_API_ENHANCED_COOKIE_H
