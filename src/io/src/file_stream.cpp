#include "io/file_stream.h"

#include <algorithm>
#include <atomic>
#include <fstream>
#include <memory>
#include <utility>

namespace musicd::io {
namespace {

constexpr std::size_t kReadChunk = 65536;

Error internal_error(std::string message) {
  return Error::make(ErrorCode::Internal, std::move(message));
}

class FileByteStream final : public IByteReader,
                             public IStreamMetadata,
                             public ISeekableReader,
                             public ILocalPath {
public:
  static Result<std::unique_ptr<IByteReader>>
  open(const std::string &path, std::string mime_type) {
    auto file = std::make_unique<std::ifstream>(path, std::ios::binary);
    if (!*file) {
      return Result<std::unique_ptr<IByteReader>>::failure(
          Error::make(ErrorCode::NotFound, "file not found"));
    }
    file->seekg(0, std::ios::end);
    const std::streamoff size = file->tellg();
    file->seekg(0, std::ios::beg);
    if (!*file) {
      return Result<std::unique_ptr<IByteReader>>::failure(
          internal_error("cannot stat file"));
    }
    StreamInfo info;
    info.mime_type = std::move(mime_type);
    info.size_bytes = static_cast<std::int64_t>(size);
    info.seekable = true;
    std::unique_ptr<IByteReader> stream(
        new FileByteStream(std::move(file), std::move(info), path));
    return Result<std::unique_ptr<IByteReader>>::success(std::move(stream));
  }

  StreamInfo info() const override { return info_; }

  Status prepare() override {
    return Status::success();
  }

  std::optional<std::string> local_path() const override { return path_; }

  Result<std::size_t, ByteIoError> read(ByteSpan buffer) override {
    if (aborted_.load()) {
      return Result<std::size_t, ByteIoError>::failure(ByteIoError::Aborted);
    }
    if (buffer.empty()) {
      return Result<std::size_t, ByteIoError>::success(0);
    }
    std::size_t want = std::min<std::size_t>(buffer.size(), kReadChunk);
    if (info_.size_bytes >= 0) {
      const std::int64_t remaining = info_.size_bytes - offset_;
      if (remaining <= 0) {
        return Result<std::size_t, ByteIoError>::success(0);
      }
      if (static_cast<std::int64_t>(want) > remaining) {
        want = static_cast<std::size_t>(remaining);
      }
    }
    file_->read(reinterpret_cast<char *>(buffer.data()),
                static_cast<std::streamsize>(want));
    const std::streamsize got = file_->gcount();
    if (got <= 0) {
      // 与旧实现一致：读错误按 EOF 处理，不把本地文件的错误暴露给客户端。
      file_->clear();
      return Result<std::size_t, ByteIoError>::success(0);
    }
    offset_ += got;
    return Result<std::size_t, ByteIoError>::success(
        static_cast<std::size_t>(got));
  }

  Result<void, ByteIoError> seek(std::int64_t offset) override {
    if (offset < 0) {
      return Result<void, ByteIoError>::failure(ByteIoError::InvalidArgument);
    }
    file_->clear();
    file_->seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!*file_) {
      return Result<void, ByteIoError>::failure(ByteIoError::Io);
    }
    offset_ = offset;
    return Result<void, ByteIoError>::success();
  }

  void abort() noexcept override { aborted_.store(true); }

private:
  FileByteStream(std::unique_ptr<std::ifstream> file, StreamInfo info,
                 std::string path)
      : file_(std::move(file)), info_(std::move(info)), path_(std::move(path)) {}

  std::unique_ptr<std::ifstream> file_;
  StreamInfo info_;
  std::string path_;
  std::int64_t offset_ = 0;
  std::atomic<bool> aborted_{false};
};
} // namespace

Result<std::unique_ptr<IByteReader>> make_file_stream(std::string path,
                                                      std::string mime_type) {
  return FileByteStream::open(path, std::move(mime_type));
}

} // namespace musicd::io