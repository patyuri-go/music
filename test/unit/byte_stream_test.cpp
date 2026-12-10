// musicd::io::IByteReader 的文件流实现测试。
//
// 只压本地文件流：远端流的「EOF vs 传输错误」区分需要真连一次上游，
// 那部分由 test/storage_test.cpp 的集成用例覆盖（这里不碰网络）。

#include "io/byte_io.h"
#include "io/file_stream.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace fs = std::filesystem;
using musicd::io::ByteIoError;
using musicd::io::ByteSpan;
using musicd::io::IByteReader;
using musicd::io::ILocalPath;
using musicd::io::ISeekableReader;
using musicd::io::IStreamMetadata;
using musicd::io::StreamInfo;
using musicd::io::as_local_path;
using musicd::io::as_seekable;
using musicd::io::as_stream_metadata;
using musicd::io::make_file_stream;
using musicd::ErrorCode;

// 每个用例一个独立临时文件，析构时删除；避免用例之间互相污染。
class TempFile {
public:
  explicit TempFile(const std::string &content) {
    static std::atomic<int> counter{0};
    path_ = fs::temp_directory_path() /
            ("musicd_byte_stream_test_" + std::to_string(::getpid()) + "_" +
             std::to_string(counter.fetch_add(1)));
    std::ofstream out(path_, std::ios::binary);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
  }
  ~TempFile() {
    std::error_code ec;
    fs::remove(path_, ec);
  }
  TempFile(const TempFile &) = delete;
  TempFile &operator=(const TempFile &) = delete;

  std::string string() const { return path_.string(); }

private:
  fs::path path_;
};

std::string readBytes(IByteReader &reader, std::size_t want) {
  std::vector<std::byte> buffer(want);
  auto chunk = reader.read(ByteSpan(buffer.data(), buffer.size()));
  EXPECT_TRUE(chunk.ok());
  if (!chunk.ok()) {
    return {};
  }
  return std::string(reinterpret_cast<const char *>(buffer.data()),
                     chunk.value());
}

TEST(ByteStreamTest, FileStreamReportsSizeAndReadsAllBytes) {
  const TempFile file("hello world");
  auto opened = make_file_stream(file.string(), "audio/mpeg");
  ASSERT_TRUE(opened.ok()) << opened.error().message;
  std::unique_ptr<IByteReader> stream = std::move(opened).value();

  IStreamMetadata *metadata = as_stream_metadata(stream.get());
  ASSERT_NE(metadata, nullptr);
  const StreamInfo info = metadata->info();
  EXPECT_EQ(info.size_bytes, 11);
  EXPECT_EQ(info.mime_type, "audio/mpeg");
  EXPECT_TRUE(info.seekable);

  EXPECT_EQ(readBytes(*stream, 5), "hello");
  EXPECT_EQ(readBytes(*stream, 1024), " world");
}

TEST(ByteStreamTest, FileStreamReturnsZeroAtEof) {
  const TempFile file("abc");
  auto opened = make_file_stream(file.string(), "");
  ASSERT_TRUE(opened.ok());
  std::unique_ptr<IByteReader> stream = std::move(opened).value();

  EXPECT_EQ(readBytes(*stream, 16), "abc");
  std::byte byte = std::byte{0};
  auto eof = stream->read(ByteSpan(&byte, 1));
  ASSERT_TRUE(eof.ok()) << "EOF 必须是成功 + 0 字节，不是失败";
  EXPECT_EQ(eof.value(), 0u);
}

TEST(ByteStreamTest, FileStreamSeekThenRead) {
  const TempFile file("0123456789");
  auto opened = make_file_stream(file.string(), "");
  ASSERT_TRUE(opened.ok());
  std::unique_ptr<IByteReader> stream = std::move(opened).value();

  ISeekableReader *seekable = as_seekable(stream.get());
  ASSERT_NE(seekable, nullptr);
  ASSERT_TRUE(seekable->seek(4).ok());
  EXPECT_EQ(readBytes(*stream, 3), "456");
}

TEST(ByteStreamTest, FileStreamExposesLocalPath) {
  const TempFile file("abc");
  auto opened = make_file_stream(file.string(), "");
  ASSERT_TRUE(opened.ok());
  std::unique_ptr<IByteReader> stream = std::move(opened).value();

  ILocalPath *local = as_local_path(stream.get());
  ASSERT_NE(local, nullptr);
  ASSERT_TRUE(local->local_path().has_value());
  EXPECT_EQ(*local->local_path(), file.string());
}

TEST(ByteStreamTest, MissingFileReturnsNotFound) {
  auto opened = make_file_stream("/nonexistent/musicd/no-such-file", "");
  ASSERT_FALSE(opened.ok());
  EXPECT_EQ(opened.error().code, ErrorCode::NotFound);
}

TEST(ByteStreamTest, NegativeSeekIsRejected) {
  const TempFile file("abc");
  auto opened = make_file_stream(file.string(), "");
  ASSERT_TRUE(opened.ok());
  std::unique_ptr<IByteReader> stream = std::move(opened).value();

  ISeekableReader *seekable = as_seekable(stream.get());
  ASSERT_NE(seekable, nullptr);
  const auto status = seekable->seek(-1);
  ASSERT_FALSE(status.ok());
  EXPECT_EQ(status.error(), ByteIoError::InvalidArgument);
}

// abort 必须幂等、可从任意线程调用；本地文件流被 abort 后，后续 read
// 返回 Aborted。
TEST(ByteStreamTest, AbortIsIdempotentAndStopsReads) {
  const TempFile file("abc");
  auto opened = make_file_stream(file.string(), "");
  ASSERT_TRUE(opened.ok());
  std::unique_ptr<IByteReader> stream = std::move(opened).value();

  std::thread first([&] { stream->abort(); });
  std::thread second([&] { stream->abort(); });
  first.join();
  second.join();
  stream->abort();

  std::byte byte = std::byte{0};
  auto chunk = stream->read(ByteSpan(&byte, 1));
  ASSERT_FALSE(chunk.ok());
  EXPECT_EQ(chunk.error(), ByteIoError::Aborted);
}

} // namespace