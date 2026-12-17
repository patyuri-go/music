#ifndef MEDIA_LIBRARY_STREAM_RESOLVE_H
#define MEDIA_LIBRARY_STREAM_RESOLVE_H

#include "io/byte_io.h"
#include "media/domain.h"
#include "media/source_ref.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace media_library {

// 跨 Lua 边界的枚举唯一数据源：X(枚举成员, 线上字符串)。
#define MEDIA_LIBRARY_STREAM_INTENT_TABLE(X)                                 \
  X(MetadataOnly, "metadata_only")                                           \
  X(OpenStream, "open_stream")

// 媒体库解析音频流的意图。
//
// MetadataOnly：只回答“这个流是什么”，不建立上游连接，size_bytes
// 允许未知（-1）。
// OpenStream：返回已经 prepare() 成功的流；库必须自己探测可用性，
// 失败时返回可回退的错误。
enum class StreamIntent {
#define MEDIA_LIBRARY_STREAM_INTENT_ENUM_ENTRY(name, wire) name,
  MEDIA_LIBRARY_STREAM_INTENT_TABLE(MEDIA_LIBRARY_STREAM_INTENT_ENUM_ENTRY)
#undef MEDIA_LIBRARY_STREAM_INTENT_ENUM_ENTRY
};

inline std::string_view stream_intent_name(StreamIntent intent) noexcept {
  switch (intent) {
#define MEDIA_LIBRARY_STREAM_INTENT_NAME_CASE(name, wire)                    \
  case StreamIntent::name:                                                   \
    return wire;
    MEDIA_LIBRARY_STREAM_INTENT_TABLE(MEDIA_LIBRARY_STREAM_INTENT_NAME_CASE)
#undef MEDIA_LIBRARY_STREAM_INTENT_NAME_CASE
  }
  return "metadata_only";
}

inline std::optional<StreamIntent>
parse_stream_intent(std::string_view text) noexcept {
#define MEDIA_LIBRARY_STREAM_INTENT_PARSE_CASE(name, wire)                   \
  if (text == wire) {                                                        \
    return StreamIntent::name;                                               \
  }
  MEDIA_LIBRARY_STREAM_INTENT_TABLE(MEDIA_LIBRARY_STREAM_INTENT_PARSE_CASE)
#undef MEDIA_LIBRARY_STREAM_INTENT_PARSE_CASE
  return std::nullopt;
}

// 流对外的元数据。只保留 HTTP 层/门面真正需要的字段；
// 长度、可 seek、etag 等共性字段继承自 StreamInfo。
// locator、kind、重定向策略、超时等实现细节留在媒体库内部。
struct StreamMetadata : musicd::io::StreamInfo {
  SourceRef owner;
  int bitrate_kbps = 0;
  std::string quality;
  std::vector<Restriction> restrictions;
};

// 一次流解析的结果。MetadataOnly 时 stream 为空。
struct ResolvedStream {
  StreamMetadata metadata;
  std::unique_ptr<musicd::io::IByteReader> stream;
};

} // namespace media_library

#endif // MEDIA_LIBRARY_STREAM_RESOLVE_H
