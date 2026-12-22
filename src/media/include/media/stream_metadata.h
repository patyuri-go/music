#ifndef MEDIA_STREAM_METADATA_H
#define MEDIA_STREAM_METADATA_H

#include "core/error.h"
#include "io/byte_io.h"
#include "media/metadata.h"

#include <functional>

namespace media::stream_metadata {

// 用 TagLib 从可 seek 的字节流读取曲目元数据（不含 mtime/封面/外部歌词）。
// format/size_bytes 也由流本身确定。取消通过 cancelled 回调与 reader->abort()
// 协作；底层错误与取消优先于 TagLib 已解析出的部分结果。
musicd::Result<metadata::TrackMeta>
scan(musicd::io::IByteReader &reader, musicd::io::ISeekableReader &seekable,
     musicd::io::IStreamMetadata &metadata,
     const std::function<bool()> &cancelled);

} // namespace media::stream_metadata

#endif // MEDIA_STREAM_METADATA_H
