#ifndef MEDIA_LIBRARY_CACHE_OBJECT_H
#define MEDIA_LIBRARY_CACHE_OBJECT_H

#include "streaming/byte_stream.h"
#include "media_library/error.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace media_library {

// 单条缓存条目的句柄。
//
// match() 返回的只读对象代表已提交条目；create() 返回的可写对象在 commit
// 成功前不落库。步骤 1 只提供接口与已提交条目的最小读取实现；临时文件写入、
// commit/abort 与引用计数在步骤 2 补齐。
class CacheObject {
public:
  virtual ~CacheObject() = default;

  virtual std::string key() const = 0;
  virtual std::string type() const = 0;
  virtual std::int64_t size() const = 0;
  virtual std::string mime_type() const = 0;

  // 缓存内容对应的上游/内容校验器；空表示未知。
  virtual std::string etag() const = 0;
  // 条目是否已被判定失效：True 时该条目的字节可能已过期。
  virtual bool invalidated() const = 0;

  // 项目使用 C++17，没有 std::span；tee 流直接从 vector<byte> 传指针+长度。
  virtual Status write(const std::byte *data, std::size_t size) = 0;
  virtual Status commit(std::string mime_type, std::string etag) = 0; // 幂等
  virtual void abort() = 0;

  virtual Result<std::unique_ptr<ByteStream>> open_read() const = 0;

  // 仅诊断；不保证文件在返回后仍然存在。要保护生命周期必须持有对象。
  virtual std::optional<std::string> path() const = 0;
};

} // namespace media_library

#endif // MEDIA_LIBRARY_CACHE_OBJECT_H
