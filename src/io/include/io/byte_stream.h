#ifndef IO_BYTE_STREAM_H
#define IO_BYTE_STREAM_H

#include "core/error.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace musicd {

// ---------------------------------------------------------------------------
// 字节流
//
// 只暴露「多大、读一块、跳一处」，不暴露底层是文件、WebDAV 还是远端 URL。
// 音频与图片共用这一个契约：二者的差异只有 mime_type 与 seekable。
// ---------------------------------------------------------------------------

struct StreamInfo {
  std::string mime_type;
  std::int64_t size_bytes = -1; // -1 表示长度未知（不支持 Range）
  bool seekable = false;        // false 表示未知或不支持 Range
  // 版本校验器：上游 Content-MD5 优先，缺失时回退 Last-Modified；
  // 本地产物用 mtime(ns)+size。空表示未知，不表示未变化。
  std::optional<std::string> etag;
};

class ByteStream {
public:
  virtual ~ByteStream() = default;

  virtual StreamInfo info() const = 0;

  // 在真正读字节之前把元信息确定下来。
  //
  // 远端流是惰性连接的：info().size_bytes 在第一次 read 之前可能是 -1。
  // 而 HTTP 层必须先有长度才能给出正确的 Content-Length，否则会按
  // 空 body 补一个 "Content-Length: 0"，客户端因此认为响应体为空。
  // 默认实现什么都不做（本地文件、已知长度的流无需探测）。
  virtual Status prepare() { return Status::success(); }

  // 返回空数组表示流已结束；返回失败表示读到一半出错。
  virtual Result<std::vector<std::byte>> read(std::size_t max_bytes) = 0;

  virtual Status seek(std::int64_t offset) = 0;

  // 中止正在进行的读取，让阻塞中的 read() 尽快返回失败。
  //
  // 用于「客户端断开」或「推送超时」：上游连接不能继续占着。默认空实现
  // （本地文件无需中止）；覆写者必须保证幂等、可从任意线程调用。
  // 显式调用，不要依赖析构 —— 析构时机由响应对象决定，可能太晚。
  virtual void cancel() {}

  // 若这是一个本地文件流，返回它的路径；否则 nullopt。
  //
  // HTTP 层据此走 Drogon 的零拷贝文件响应（Range / 206 / 416 由框架处理），
  // 不必把文件内容读进内存再推送。
  virtual std::optional<std::string> local_path() const {
    return std::nullopt;
  }
};

// 音频只是「可 seek 的字节流」；保留别名让既有调用点零改动。
using AudioStream = ByteStream;

} // namespace musicd

namespace media_library {
using musicd::AudioStream;
using musicd::ByteStream;
using musicd::StreamInfo;
} // namespace media_library

#endif // IO_BYTE_STREAM_H
