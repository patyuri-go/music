#ifndef MEDIA_LIBRARY_CACHE_DESCRIPTOR_H
#define MEDIA_LIBRARY_CACHE_DESCRIPTOR_H

#include <string>
#include <string_view>

namespace media_library {

// 缓存描述符：调用方只表达「缓存什么」，不暴露存储路径。
//
// resource_id 由媒体库从实体身份派生（例如 owner + artwork_id），缓存库
// 不解析媒体语义；variant 区分同一资源的不同版本（front/back 等）。
struct ImageCacheDescriptor {
  std::string resource_id;
  std::string variant;
};

// 与 SHA key 一起落库的类型，避免未来音频缓存与图片缓存撞 key。
inline constexpr std::string_view kImageCacheType = "image";

// SHA-256("image|" + resource_id + "|" + variant)，小写十六进制。
std::string image_cache_key(const ImageCacheDescriptor &desc);

} // namespace media_library

#endif // MEDIA_LIBRARY_CACHE_DESCRIPTOR_H
