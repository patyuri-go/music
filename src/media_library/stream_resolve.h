#ifndef MEDIA_LIBRARY_STREAM_RESOLVE_H
#define MEDIA_LIBRARY_STREAM_RESOLVE_H

#include "streaming/byte_stream.h"
#include "media_library/domain.h"
#include "media_library/source_ref.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace media_library {

// 媒体库解析音频流的意图。
//
// MetadataOnly：只回答“这个流是什么”，不建立上游连接，size_bytes
// 允许未知（-1）。
// OpenStream：返回已经 prepare() 成功的流；库必须自己探测可用性，
// 失败时返回可回退的错误。
enum class StreamIntent { MetadataOnly, OpenStream };

// 流对外的元数据。只保留 HTTP 层/门面真正需要的字段；
// 长度、可 seek、etag 等共性字段继承自 StreamInfo。
// locator、kind、重定向策略、超时等实现细节留在媒体库内部。
struct StreamMetadata : StreamInfo {
  SourceRef owner;
  int bitrate_kbps = 0;
  std::string quality;
  std::vector<Restriction> restrictions;
};

// 一次流解析的结果。MetadataOnly 时 stream 为空。
struct ResolvedStream {
  StreamMetadata metadata;
  std::unique_ptr<ByteStream> stream;
};

} // namespace media_library

#endif // MEDIA_LIBRARY_STREAM_RESOLVE_H
