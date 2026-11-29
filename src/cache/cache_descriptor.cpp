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
  return sha256_hex(payload);
}

} // namespace media_library
