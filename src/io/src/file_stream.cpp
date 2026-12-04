#include "io/file_stream.h"

#include <algorithm>
#include <fstream>
#include <memory>
#include <utility>

namespace media_library {
namespace {

constexpr std::size_t kReadChunk = 65536;

Error internal_error(std::string message) {
  return Error::make(ErrorCode::Internal, std::move(message));
}

class FileByteStream final : public ByteStream {
public:
  static Result<std::unique_ptr<ByteStream>> open(const std::string &path,
                                                  std::string mime_type) {
    auto file = std::make_unique<std::ifstream>(path, std::ios::binary);
    if (!*file) {
      return Result<std::unique_ptr<ByteStream>>::failure(
          Error::make(ErrorCode::NotFound, "file not found"));
    }
    file->seekg(0, std::ios::end);
    const std::streamoff size = file->tellg();
    file->seekg(0, std::ios::beg);
    if (!*file) {
      return Result<std::unique_ptr<ByteStream>>::failure(
          internal_error("cannot stat file"));
    }
    StreamInfo info;
    info.mime_type = std::move(mime_type);
    info.size_bytes = static_cast<std::int64_t>(size);
    info.seekable = true;
    std::unique_ptr<ByteStream> stream(
        new FileByteStream(std::move(file), std::move(info), path));
    return Result<std::unique_ptr<ByteStream>>::success(std::move(stream));
  }

  StreamInfo info() const override { return info_; }

  std::optional<std::string> local_path() const override { return path_; }

  Result<std::vector<std::byte>> read(std::size_t max_bytes) override {
    if (max_bytes == 0) {
      return Result<std::vector<std::byte>>::success({});
    }
    std::size_t want = std::min<std::size_t>(max_bytes, kReadChunk);
    if (info_.size_bytes >= 0) {
      const std::int64_t remaining = info_.size_bytes - offset_;
      if (remaining <= 0) {
        return Result<std::vector<std::byte>>::success({});
      }
      if (static_cast<std::int64_t>(want) > remaining) {
        want = static_cast<std::size_t>(remaining);
      }
    }
    std::vector<std::byte> out(want);
    file_->read(reinterpret_cast<char *>(out.data()),
                static_cast<std::streamsize>(want));
    const std::streamsize got = file_->gcount();
    if (got <= 0) {
      file_->clear();
      return Result<std::vector<std::byte>>::success({});
    }
    out.resize(static_cast<std::size_t>(got));
    offset_ += got;
    return Result<std::vector<std::byte>>::success(std::move(out));
  }

  Status seek(std::int64_t offset) override {
    if (offset < 0) {
      return Status::failure(
          Error::make(ErrorCode::InvalidRequest, "negative seek offset"));
    }
    file_->clear();
    file_->seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!*file_) {
      return Status::failure(internal_error("cannot seek file"));
    }
    offset_ = offset;
    return Status::success();
  }

private:
  FileByteStream(std::unique_ptr<std::ifstream> file, StreamInfo info,
                 std::string path)
      : file_(std::move(file)), info_(std::move(info)), path_(std::move(path)) {}

  std::unique_ptr<std::ifstream> file_;
  StreamInfo info_;
  std::string path_;
  std::int64_t offset_ = 0;
};
} // namespace

Result<std::unique_ptr<ByteStream>> make_file_stream(std::string path,
                                                     std::string mime_type) {
  return FileByteStream::open(path, std::move(mime_type));
}

} // namespace media_library
