#ifndef STORAGE_STORAGE_READER_H
#define STORAGE_STORAGE_READER_H

#include "core/error.h"
#include "core/request_cancel.h"
#include "io/byte_io.h"

#include <memory>
#include <string_view>

namespace storage {

// 打开后端存储实体时携带的请求上下文。
//
// 这里只放横切状态，不放 mime/size/seekable/timeout：这些参数由存储桥
// 自己决定，调用方不应该知道 HTTP 细节。
struct OpenOptions {
  std::shared_ptr<musicd::RequestCancel> cancel;
};

// 从实体 id 取字节的抽象。实现可以是 HTTP 存储桥、测试替身或未来的
// 其他后端；调用方只依赖这个接口。
class IStorageReader {
public:
  virtual ~IStorageReader() = default;

  // 惰性打开：只校验实体 id 并构造 reader。真正连接、探测响应头、Range
  // 重连由返回的 reader 的 prepare()/read() 完成。
  //
  // 空 id 或非法 UUID 返回 InvalidRequest；上游错误延后到首次读取。
  virtual musicd::Result<std::unique_ptr<musicd::io::IByteReader>>
  open(std::string_view entity_id, const OpenOptions &options) const = 0;
};

// 校验 8-4-4-4-12 形状的 UUID。前后空白会被忽略。
bool valid_entity_id(std::string_view entity_id);

} // namespace storage

#endif // STORAGE_STORAGE_READER_H
