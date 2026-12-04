#ifndef CORE_MIME_H
#define CORE_MIME_H

#include <filesystem>
#include <string>

namespace musicd {

// 按文件扩展名推断 MIME；未知类型回退 application/octet-stream。
std::string mimeType(const std::filesystem::path &path);

} // namespace musicd

#endif // CORE_MIME_H
