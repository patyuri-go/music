#ifndef MEDIA_LIBRARY_ARTWORK_CACHE_H
#define MEDIA_LIBRARY_ARTWORK_CACHE_H

#include "cache/cache_descriptor.h"
#include "media_library/domain.h"

#include <optional>
#include <string>

namespace media_library {

// 由 ArtworkRef 生成缓存身份：owner 字符串；variant 取 ArtworkRef.kind
// （空时回落 primary）；width/height 原样带上，作为尺寸变体参与缓存键。
ImageCacheDescriptor image_cache_descriptor_for(const ArtworkRef &ref);

// 本地源文件的稳定内容标签：mtime(ns) + size。
// 文件不存在/不是普通文件时返回 nullopt。
std::optional<std::string> local_file_cache_tag(const std::string &path);

} // namespace media_library

#endif // MEDIA_LIBRARY_ARTWORK_CACHE_H
