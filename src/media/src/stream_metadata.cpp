#include "media/stream_metadata.h"

#include <taglib/audioproperties.h>
#include <taglib/flacfile.h>
#include <taglib/mp4file.h>
#include <taglib/mpegfile.h>
#include <taglib/opusfile.h>
#include <taglib/tag.h>
#include <taglib/tbytevector.h>
#include <taglib/tfile.h>
#include <taglib/tiostream.h>
#include <taglib/tpropertymap.h>
#include <taglib/vorbisfile.h>
#include <taglib/wavfile.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace media::stream_metadata {
namespace io = musicd::io;
using musicd::Error;
using musicd::ErrorCode;
using musicd::Result;
using musicd::Status;
namespace {

Error unsupported(std::string message) {
  return Error::make(ErrorCode::Unsupported, std::move(message));
}

Error cancelled_error() {
  return Error::make(ErrorCode::Cancelled, "扫描已取消");
}

Error from_byte_error(io::ByteIoError error) {
  if (error == io::ByteIoError::Disconnected) {
    Error out =
        Error::make(ErrorCode::ProviderUnavailable, "字节流连接中断");
    out.retryable = true;
    return out;
  }
  if (error == io::ByteIoError::Aborted) {
    return cancelled_error();
  }
  if (error == io::ByteIoError::TooLarge) {
    return unsupported("字节流过大");
  }
  if (error == io::ByteIoError::InvalidArgument) {
    return Error::make(ErrorCode::InvalidRequest, "字节流操作参数无效");
  }
  return Error::make(ErrorCode::Internal, "字节流读取失败");
}

Error from_prepare_error(const Error &error) {
  if (error.code == ErrorCode::Cancelled) {
    return cancelled_error();
  }
  if (error.code == ErrorCode::ProviderUnavailable ||
      error.code == ErrorCode::Timeout ||
      error.code == ErrorCode::RateLimited) {
    Error out = Error::make(ErrorCode::ProviderUnavailable,
                            error.message.empty() ? "无法确定流长度"
                                                  : error.message);
    out.retryable = true;
    return out;
  }
  if (error.code == ErrorCode::Unsupported) {
    return unsupported(error.message.empty() ? "无法确定流长度" : error.message);
  }
  if (error.code == ErrorCode::InvalidRequest) {
    return Error::make(ErrorCode::InvalidRequest, error.message);
  }
  return Error::make(ErrorCode::Internal,
                     error.message.empty() ? "流准备失败" : error.message);
}

// ---------------------------------------------------------------------------
// TagLib 只读 IOStream：包装宿主字节流，记录首个错误与截断/取消标志。

class StreamAdapter final : public TagLib::IOStream {
public:
  StreamAdapter(io::IByteReader &reader, io::ISeekableReader &seekable,
                std::int64_t length, std::function<bool()> cancelled)
      : reader_(reader), seekable_(seekable), length_(length),
        cancelled_fn_(std::move(cancelled)) {}

  TagLib::FileName name() const override { return "stream"; }

  TagLib::ByteVector readBlock(std::size_t length) override {
    if (check_cancelled()) {
      return {};
    }
    if (error_.has_value()) {
      return {};
    }
    if (length == 0 || offset_ >= length_) {
      return {};
    }
    const std::uint64_t remaining =
        static_cast<std::uint64_t>(length_) - static_cast<std::uint64_t>(offset_);
    const std::size_t wanted = static_cast<std::size_t>(
        std::min<std::uint64_t>(remaining, static_cast<std::uint64_t>(length)));
    if (wanted == 0) {
      return {};
    }
    TagLib::ByteVector data(wanted, 0);
    std::size_t got = 0;
    while (got < wanted) {
      if (check_cancelled()) {
        return {};
      }
      const auto result = reader_.read(io::ByteSpan(
          reinterpret_cast<std::byte *>(data.data() + got), wanted - got));
      if (!result.ok()) {
        if (check_cancelled() || result.error() == io::ByteIoError::Aborted) {
          mark_cancelled();
        } else {
          error_ = result.error();
        }
        return got == 0 ? TagLib::ByteVector()
                        : TagLib::ByteVector(data.data(),
                                             static_cast<unsigned int>(got));
      }
      const std::size_t count = result.value();
      if (offset_ + static_cast<std::int64_t>(count) < offset_) {
        error_ = io::ByteIoError::TooLarge;
        return {};
      }
      if (count == 0) {
        if (offset_ < length_) {
          truncated_ = true;
        }
        break;
      }
      got += count;
      offset_ += static_cast<std::int64_t>(count);
      if (got == wanted) {
        break;
      }
    }
    if (got == 0) {
      return {};
    }
    return TagLib::ByteVector(data.data(), static_cast<unsigned int>(got));
  }

  void writeBlock(const TagLib::ByteVector &) override {}
  void insert(const TagLib::ByteVector &, TagLib::offset_t, std::size_t) override {}
  void removeBlock(TagLib::offset_t, std::size_t) override {}
  bool readOnly() const override { return true; }
  bool isOpen() const override { return true; }

  void seek(TagLib::offset_t offset, Position p = Beginning) override {
    if (check_cancelled() || error_.has_value()) {
      return;
    }
    std::int64_t base = 0;
    if (p == Current) {
      base = offset_;
    } else if (p == End) {
      base = length_;
    }
    if (offset < 0 && base < -offset) {
      error_ = io::ByteIoError::InvalidArgument;
      return;
    }
    const std::int64_t target = base + static_cast<std::int64_t>(offset);
    if (target < 0) {
      error_ = io::ByteIoError::InvalidArgument;
      return;
    }
    const auto result = seekable_.seek(target);
    if (!result.ok()) {
      if (check_cancelled() || result.error() == io::ByteIoError::Aborted) {
        mark_cancelled();
      } else {
        error_ = result.error();
      }
      return;
    }
    offset_ = target;
  }

  void clear() override {}
  TagLib::offset_t tell() const override { return offset_; }
  TagLib::offset_t length() override { return length_; }
  void truncate(TagLib::offset_t) override {}

  bool was_cancelled() const noexcept { return cancelled_; }
  std::optional<io::ByteIoError> error() const noexcept { return error_; }
  bool truncated() const noexcept { return truncated_; }

  // 返回 false 表示已取消。
  bool check_cancelled() {
    if (!cancelled_ && cancelled_fn_) {
      try {
        if (cancelled_fn_()) {
          mark_cancelled();
        }
      } catch (...) {
      }
    }
    return cancelled_;
  }

  void mark_cancelled() noexcept { cancelled_ = true; }

private:
  io::IByteReader &reader_;
  io::ISeekableReader &seekable_;
  std::int64_t length_ = 0;
  std::int64_t offset_ = 0;
  std::function<bool()> cancelled_fn_;
  bool cancelled_ = false;
  bool truncated_ = false;
  std::optional<io::ByteIoError> error_;
};

// ---------------------------------------------------------------------------
// 格式探测（只看字节内容，白名单外一律 unsupported）

enum class Format { Mp3, Flac, M4a, OggVorbis, OggOpus, Wav };

const char *format_name(Format format) {
  switch (format) {
  case Format::Mp3:
    return "mp3";
  case Format::Flac:
    return "flac";
  case Format::M4a:
    return "m4a";
  case Format::OggVorbis:
  case Format::OggOpus:
    return "ogg";
  case Format::Wav:
    return "wav";
  }
  return "";
}

bool starts_with(const std::vector<unsigned char> &bytes, std::size_t offset,
                 const char *magic, std::size_t magic_size) {
  if (offset > bytes.size() || bytes.size() - offset < magic_size) {
    return false;
  }
  return std::memcmp(bytes.data() + offset, magic, magic_size) == 0;
}

bool looks_like_mpeg_sync(const unsigned char *bytes, std::size_t size) {
  if (size < 4 || bytes[0] != 0xFF) {
    return false;
  }
  const unsigned char b1 = bytes[1];
  if ((b1 & 0xE0) != 0xE0) {
    return false;
  }
  const unsigned version = (b1 >> 3) & 0x03;
  const unsigned layer = (b1 >> 1) & 0x03;
  if (version == 1 || layer == 0) {
    return false;
  }
  const unsigned bitrate_index = (bytes[2] >> 4) & 0x0F;
  const unsigned sample_rate_index = (bytes[2] >> 2) & 0x03;
  return bitrate_index != 0x0F && sample_rate_index != 0x03;
}

bool id3v2_skip(const std::vector<unsigned char> &head, std::int64_t total,
                std::int64_t &skip) {
  if (head.size() < 10 || !starts_with(head, 0, "ID3", 3)) {
    return false;
  }
  if ((head[6] | head[7] | head[8] | head[9]) & 0x80) {
    return false;
  }
  const std::int64_t size = (static_cast<std::int64_t>(head[6]) << 21) |
                            (static_cast<std::int64_t>(head[7]) << 14) |
                            (static_cast<std::int64_t>(head[8]) << 7) |
                            static_cast<std::int64_t>(head[9]);
  skip = 10 + size;
  if ((head[5] & 0x10) != 0) {
    skip += 10;
  }
  return skip > 0 && skip < total;
}

std::optional<Format>
detect_format(StreamAdapter &stream, std::int64_t total) {
  stream.seek(0, TagLib::IOStream::Beginning);
  if (stream.was_cancelled() || stream.error().has_value()) {
    return std::nullopt;
  }
  TagLib::ByteVector first = stream.readBlock(128);
  if (stream.was_cancelled() || stream.error().has_value()) {
    return std::nullopt;
  }
  std::vector<unsigned char> head(
      reinterpret_cast<const unsigned char *>(first.data()),
      reinterpret_cast<const unsigned char *>(first.data()) + first.size());
  if (head.empty()) {
    return std::nullopt;
  }

  std::int64_t id3_skip = 0;
  if (id3v2_skip(head, total, id3_skip)) {
    stream.seek(id3_skip, TagLib::IOStream::Beginning);
    if (stream.was_cancelled() || stream.error().has_value()) {
      return std::nullopt;
    }
    TagLib::ByteVector after = stream.readBlock(64);
    const auto *raw = reinterpret_cast<const unsigned char *>(after.data());
    std::vector<unsigned char> tail(raw, raw + after.size());
    if (starts_with(tail, 0, "fLaC", 4)) {
      return Format::Flac;
    }
    if (looks_like_mpeg_sync(raw, tail.size())) {
      return Format::Mp3;
    }
    return std::nullopt;
  }

  if (starts_with(head, 0, "fLaC", 4)) {
    return Format::Flac;
  }
  if (head.size() >= 12 && starts_with(head, 0, "RIFF", 4) &&
      starts_with(head, 8, "WAVE", 4)) {
    return Format::Wav;
  }
  if (starts_with(head, 0, "OggS", 4)) {
    if (head.size() < 27) {
      return std::nullopt;
    }
    const std::size_t segments = head[26];
    const std::size_t payload = 27 + segments;
    if (head.size() < payload) {
      return std::nullopt;
    }
    if (head.size() - payload >= 7 &&
        head[payload] == 0x01 &&
        std::memcmp(head.data() + payload + 1, "vorbis", 6) == 0) {
      return Format::OggVorbis;
    }
    if (head.size() - payload >= 8 &&
        std::memcmp(head.data() + payload, "OpusHead", 8) == 0) {
      return Format::OggOpus;
    }
    return std::nullopt;
  }
  if (head.size() >= 12 && starts_with(head, 4, "ftyp", 4)) {
    return Format::M4a;
  }
  if (looks_like_mpeg_sync(head.data(), head.size())) {
    return Format::Mp3;
  }
  return std::nullopt;
}

// ---------------------------------------------------------------------------
// 字段提取（沿用现有 media::metadata 的 TagLib 语义）

std::vector<std::string>
read_album_artists(const TagLib::PropertyMap &props) {
  std::vector<std::string> out;
  const auto it = props.find(TagLib::String("ALBUMARTIST"));
  if (it != props.end()) {
    for (const auto &value : it->second) {
      for (auto &name : metadata::splitArtists(value.to8Bit(true))) {
        out.push_back(std::move(name));
      }
    }
  }
  return out;
}

std::string read_embedded_lyrics(const TagLib::PropertyMap &props) {
  for (const char *key : {"LYRICS", "UNSYNCEDLYRICS", "LYRIC"}) {
    const auto it = props.find(TagLib::String(key));
    if (it != props.end() && !it->second.isEmpty()) {
      const std::string text = it->second.front().to8Bit(true);
      if (!text.empty()) {
        return text;
      }
    }
  }
  return {};
}

metadata::TrackMeta extract_meta(TagLib::File &file,
                                 const TagLib::PropertyMap &props,
                                 Format format, std::int64_t size_bytes) {
  metadata::TrackMeta meta;
  if (const TagLib::Tag *tag = file.tag()) {
    meta.title = tag->title().to8Bit(true);
    meta.artist = tag->artist().to8Bit(true);
    meta.artists = metadata::splitArtists(meta.artist);
    meta.album = tag->album().to8Bit(true);
    meta.year = static_cast<int>(tag->year());
    meta.genre = tag->genre().to8Bit(true);
    meta.track_no = static_cast<int>(tag->track());
  }
  meta.album_artists = read_album_artists(props);
  if (meta.album_artists.empty()) {
    meta.album_artists = meta.artists;
  }
  meta.disc_no = 1;
  {
    const auto it = props.find(TagLib::String("DISCNUMBER"));
    if (it != props.end() && !it->second.isEmpty()) {
      const int disc = it->second.front().toInt();
      if (disc > 0) {
        meta.disc_no = disc;
      }
    }
  }
  if (const TagLib::AudioProperties *audio = file.audioProperties()) {
    meta.duration_ms = audio->lengthInMilliseconds();
    meta.bitrate = audio->bitrate();
    meta.sample_rate = audio->sampleRate();
    meta.channels = audio->channels();
  }
  meta.format = format_name(format);
  meta.size_bytes = static_cast<long long>(size_bytes);
  meta.lyrics = read_embedded_lyrics(props);
  return meta;
}

} // namespace

Result<metadata::TrackMeta>
scan(io::IByteReader &reader, io::ISeekableReader &seekable,
     io::IStreamMetadata &metadata,
     const std::function<bool()> &cancelled) {
  const auto is_cancelled = [&cancelled]() {
    try {
      return cancelled && cancelled();
    } catch (...) {
      return false;
    }
  };

  // 固定从媒体偏移 0 开始，忽略调用前的流游标。
  {
    const auto seek_result = seekable.seek(0);
    if (!seek_result.ok()) {
      return Result<metadata::TrackMeta>::failure(
          from_byte_error(seek_result.error()));
    }
  }
  if (is_cancelled()) {
    return Result<metadata::TrackMeta>::failure(cancelled_error());
  }

  io::StreamInfo info;
  try {
    info = metadata.info();
  } catch (const std::exception &error) {
    return Result<metadata::TrackMeta>::failure(Error::make(
        ErrorCode::Internal, std::string("读取流信息失败: ") + error.what()));
  } catch (...) {
    return Result<metadata::TrackMeta>::failure(
        Error::make(ErrorCode::Internal, "读取流信息失败"));
  }
  if (is_cancelled()) {
    return Result<metadata::TrackMeta>::failure(cancelled_error());
  }
  if (!info.seekable) {
    return Result<metadata::TrackMeta>::failure(unsupported("字节流不可 seek"));
  }
  if (info.size_bytes < 0) {
    Status prepared = Status::success();
    try {
      prepared = metadata.prepare();
    } catch (const std::exception &error) {
      return Result<metadata::TrackMeta>::failure(Error::make(
          ErrorCode::Internal, std::string("流准备异常: ") + error.what()));
    } catch (...) {
      return Result<metadata::TrackMeta>::failure(
          Error::make(ErrorCode::Internal, "流准备异常"));
    }
    if (!prepared.ok()) {
      return Result<metadata::TrackMeta>::failure(
          from_prepare_error(prepared.error()));
    }
    if (is_cancelled()) {
      return Result<metadata::TrackMeta>::failure(cancelled_error());
    }
    try {
      info = metadata.info();
    } catch (const std::exception &error) {
      return Result<metadata::TrackMeta>::failure(Error::make(
          ErrorCode::Internal, std::string("读取流信息失败: ") + error.what()));
    } catch (...) {
      return Result<metadata::TrackMeta>::failure(
          Error::make(ErrorCode::Internal, "读取流信息失败"));
    }
    if (!info.seekable) {
      return Result<metadata::TrackMeta>::failure(unsupported("字节流不可 seek"));
    }
  }
  if (info.size_bytes <= 0) {
    return Result<metadata::TrackMeta>::failure(unsupported("字节流为空或长度未知"));
  }
  const std::int64_t total = info.size_bytes;

  // prepare 可能移动了游标，重新定位到 0。
  {
    const auto seek_result = seekable.seek(0);
    if (!seek_result.ok()) {
      return Result<metadata::TrackMeta>::failure(
          from_byte_error(seek_result.error()));
    }
  }

  StreamAdapter stream(reader, seekable, total, is_cancelled);
  const std::optional<Format> detected = detect_format(stream, total);
  if (stream.was_cancelled()) {
    return Result<metadata::TrackMeta>::failure(cancelled_error());
  }
  if (stream.error().has_value()) {
    return Result<metadata::TrackMeta>::failure(from_byte_error(*stream.error()));
  }
  if (stream.truncated()) {
    return Result<metadata::TrackMeta>::failure(unsupported("字节流被截断"));
  }
  if (!detected.has_value()) {
    return Result<metadata::TrackMeta>::failure(unsupported("无法识别的音频格式"));
  }
  const Format format = *detected;

  // 探测末尾一个字节，确认声明长度没有超出实际可读数据。
  stream.seek(total - 1, TagLib::IOStream::Beginning);
  if (!stream.was_cancelled() && !stream.error().has_value()) {
    const TagLib::ByteVector last = stream.readBlock(1);
    if (stream.was_cancelled()) {
      return Result<metadata::TrackMeta>::failure(cancelled_error());
    }
    if (stream.error().has_value()) {
      return Result<metadata::TrackMeta>::failure(from_byte_error(*stream.error()));
    }
    if (last.isEmpty()) {
      return Result<metadata::TrackMeta>::failure(unsupported("字节流被截断"));
    }
  }
  stream.seek(0, TagLib::IOStream::Beginning);
  if (stream.was_cancelled()) {
    return Result<metadata::TrackMeta>::failure(cancelled_error());
  }
  if (stream.error().has_value()) {
    return Result<metadata::TrackMeta>::failure(from_byte_error(*stream.error()));
  }

  std::unique_ptr<TagLib::File> file;
  try {
    switch (format) {
    case Format::Mp3:
      file = std::make_unique<TagLib::MPEG::File>(
          &stream, true, TagLib::AudioProperties::Average);
      break;
    case Format::Flac:
      file = std::make_unique<TagLib::FLAC::File>(
          &stream, true, TagLib::AudioProperties::Average);
      break;
    case Format::M4a:
      file = std::make_unique<TagLib::MP4::File>(
          &stream, true, TagLib::AudioProperties::Average);
      break;
    case Format::OggVorbis:
      file = std::make_unique<TagLib::Ogg::Vorbis::File>(
          &stream, true, TagLib::AudioProperties::Average);
      break;
    case Format::OggOpus:
      file = std::make_unique<TagLib::Ogg::Opus::File>(
          &stream, true, TagLib::AudioProperties::Average);
      break;
    case Format::Wav:
      file = std::make_unique<TagLib::RIFF::WAV::File>(
          &stream, true, TagLib::AudioProperties::Average);
      break;
    }
  } catch (const std::exception &) {
    if (stream.was_cancelled() || is_cancelled()) {
      return Result<metadata::TrackMeta>::failure(cancelled_error());
    }
    if (stream.error().has_value()) {
      return Result<metadata::TrackMeta>::failure(
          from_byte_error(*stream.error()));
    }
    return Result<metadata::TrackMeta>::failure(unsupported("音频文件解析失败"));
  } catch (...) {
    if (stream.was_cancelled() || is_cancelled()) {
      return Result<metadata::TrackMeta>::failure(cancelled_error());
    }
    if (stream.error().has_value()) {
      return Result<metadata::TrackMeta>::failure(
          from_byte_error(*stream.error()));
    }
    return Result<metadata::TrackMeta>::failure(unsupported("音频文件解析失败"));
  }
  if (!file) {
    if (stream.was_cancelled() || is_cancelled()) {
      return Result<metadata::TrackMeta>::failure(cancelled_error());
    }
    if (stream.error().has_value()) {
      return Result<metadata::TrackMeta>::failure(
          from_byte_error(*stream.error()));
    }
    return Result<metadata::TrackMeta>::failure(unsupported("音频文件解析失败"));
  }

  TagLib::PropertyMap props;
  try {
    props = file->properties();
  } catch (const std::exception &) {
    if (stream.was_cancelled() || is_cancelled()) {
      return Result<metadata::TrackMeta>::failure(cancelled_error());
    }
    if (stream.error().has_value()) {
      return Result<metadata::TrackMeta>::failure(
          from_byte_error(*stream.error()));
    }
    return Result<metadata::TrackMeta>::failure(unsupported("音频标签解析失败"));
  } catch (...) {
    if (stream.was_cancelled() || is_cancelled()) {
      return Result<metadata::TrackMeta>::failure(cancelled_error());
    }
    if (stream.error().has_value()) {
      return Result<metadata::TrackMeta>::failure(
          from_byte_error(*stream.error()));
    }
    return Result<metadata::TrackMeta>::failure(unsupported("音频标签解析失败"));
  }

  if (stream.was_cancelled() || is_cancelled()) {
    return Result<metadata::TrackMeta>::failure(cancelled_error());
  }
  if (stream.error().has_value()) {
    return Result<metadata::TrackMeta>::failure(from_byte_error(*stream.error()));
  }
  if (stream.truncated()) {
    return Result<metadata::TrackMeta>::failure(unsupported("字节流被截断"));
  }

  const TagLib::AudioProperties *audio = file->audioProperties();
  if (!file->isValid() || audio == nullptr || audio->sampleRate() <= 0 ||
      audio->channels() <= 0) {
    return Result<metadata::TrackMeta>::failure(unsupported("没有有效的音频流"));
  }

  metadata::TrackMeta meta = extract_meta(*file, props, format, total);
  if (stream.was_cancelled() || is_cancelled()) {
    return Result<metadata::TrackMeta>::failure(cancelled_error());
  }
  if (stream.error().has_value()) {
    return Result<metadata::TrackMeta>::failure(from_byte_error(*stream.error()));
  }
  return Result<metadata::TrackMeta>::success(std::move(meta));
}

} // namespace media::stream_metadata
