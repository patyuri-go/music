#ifndef MEDIA_LIBRARY_SHA256_H
#define MEDIA_LIBRARY_SHA256_H

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

namespace media_library {

// 增量 SHA-256，返回小写十六进制。
//
// 从旧 image_cache.cpp 的 ContentHasher 提取而来，避免为缓存 key 再引入
// 一套哈希实现或新的加密依赖（OpenSSL 已在构建里）。
class Sha256 {
public:
  Sha256();
  ~Sha256();

  Sha256(const Sha256 &) = delete;
  Sha256 &operator=(const Sha256 &) = delete;

  void update(const void *data, std::size_t size);
  void update(std::string_view data);

  // 只能调用一次；之后 update 会抛 std::logic_error。
  std::string final_hex();

private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

// 一次性计算。OpenSSL 不可用时抛 std::runtime_error。
std::string sha256_hex(std::string_view data);

} // namespace media_library

#endif // MEDIA_LIBRARY_SHA256_H
