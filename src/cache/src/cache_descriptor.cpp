#include "cache/cache_descriptor.h"

#include "cache/sha256.h"

namespace media_library {

std::string image_cache_key(const ImageCacheDescriptor &desc) {
  std::string payload;
  payload.reserve(kImageCacheType.size() + desc.resource_id.size() +
                  desc.variant.size() + 2);
  payload.append(kImageCacheType);
  payload.push_back('|');
  payload.append(desc.resource_id);
  payload.push_back('|');
  payload.append(desc.variant);
  // 尺寸只在成对出现时参与 key：无尺寸请求的 payload 与旧版逐字节一致。
  if (desc.width.has_value() && desc.height.has_value()) {
    payload.push_back('|');
    payload.append(std::to_string(*desc.width));
    payload.push_back('|');
    payload.append(std::to_string(*desc.height));
  }
  return sha256_hex(payload);
}

} // namespace media_library
