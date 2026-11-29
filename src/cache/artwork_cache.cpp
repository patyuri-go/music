#include "cache/artwork_cache.h"

#include "media_library/source_ref.h"

#include <cstdint>
#include <string>
#include <sys/stat.h>

namespace media_library {

ImageCacheDescriptor image_cache_descriptor_for(const ArtworkRef &ref) {
  std::string resource_id = to_string(ref.owner);
  if (ref.artwork_id.has_value() && !ref.artwork_id->empty()) {
    resource_id.push_back('|');
    resource_id += *ref.artwork_id;
  }
  ImageCacheDescriptor descriptor;
  descriptor.resource_id = std::move(resource_id);
  descriptor.variant = ref.kind.empty() ? std::string("primary") : ref.kind;
  return descriptor;
}

std::optional<std::string> local_file_cache_tag(const std::string &path) {
  struct stat statbuf {};
  if (::stat(path.c_str(), &statbuf) != 0 || !S_ISREG(statbuf.st_mode)) {
    return std::nullopt;
  }
  std::int64_t mtime_ns = 0;
#if defined(__linux__)
  mtime_ns = static_cast<std::int64_t>(statbuf.st_mtim.tv_sec) * 1000000000LL +
             static_cast<std::int64_t>(statbuf.st_mtim.tv_nsec);
#else
  mtime_ns = static_cast<std::int64_t>(statbuf.st_mtime) * 1000000000LL;
#endif
  return std::to_string(mtime_ns) + ":" +
         std::to_string(static_cast<std::uintmax_t>(statbuf.st_size));
}

} // namespace media_library
