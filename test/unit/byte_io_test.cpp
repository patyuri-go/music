// 字节流接口契约测试。
//
// 这里用最小假实现固定 IByteReader / IByteWriter 的语义：短读由调用方循环、
// 0 表示 EOF、abort 幂等且中止后 read 返回 Aborted、能力查询不支持时返回
// nullptr，以及 writer 的 finish/析构契约。

#include "io/byte_io.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

using musicd::io::as_local_path;
using musicd::io::as_seekable;
using musicd::io::as_stream_metadata;
using musicd::io::ByteIoError;
using musicd::io::ByteSpan;
using musicd::io::ConstByteSpan;
using musicd::io::IByteReader;
using musicd::io::IByteWriter;
using musicd::io::ILocalPath;
using musicd::io::ISeekableReader;
using musicd::io::IStreamMetadata;
using musicd::io::StreamInfo;
using musicd::io::to_error;

// 每次最多返回 max_chunk 字节，用来验证调用方必须自己循环拼满。
class ChunkedReader final : public IByteReader {
public:
  ChunkedReader(std::string data, std::size_t max_chunk)
      : data_(std::move(data)), max_chunk_(max_chunk) {}

  musicd::Result<std::size_t, ByteIoError> read(ByteSpan buffer) override {
    if (aborted_.load(std::memory_order_relaxed)) {
      return musicd::Result<std::size_t, ByteIoError>::failure(
          ByteIoError::Aborted);
    }
    if (buffer.empty()) {
      return musicd::Result<std::size_t, ByteIoError>::success(0);
    }
    if (offset_ >= data_.size()) {
      return musicd::Result<std::size_t, ByteIoError>::success(0);
    }
    const std::size_t remaining = data_.size() - offset_;
    const std::size_t count = std::min({buffer.size(), max_chunk_, remaining});
    std::memcpy(buffer.data(), data_.data() + offset_, count);
    offset_ += count;
    return musicd::Result<std::size_t, ByteIoError>::success(count);
  }

  void abort() noexcept override {
    aborted_.store(true, std::memory_order_relaxed);
  }

private:
  std::string data_;
  std::size_t max_chunk_ = 1;
  std::size_t offset_ = 0;
  std::atomic<bool> aborted_{false};
};

// 只实现最基础的读接口，用于验证能力查询返回 nullptr。
class PlainReader final : public IByteReader {
public:
  musicd::Result<std::size_t, ByteIoError> read(ByteSpan) override {
    return musicd::Result<std::size_t, ByteIoError>::success(0);
  }
};

// 读固定错误，验证错误透传。
class FailingReader final : public IByteReader {
public:
  explicit FailingReader(ByteIoError error) : error_(error) {}

  musicd::Result<std::size_t, ByteIoError> read(ByteSpan) override {
    return musicd::Result<std::size_t, ByteIoError>::failure(error_);
  }

private:
  ByteIoError error_;
};

// 实现全部可选能力，用于验证查询成功路径。
class FullReader final : public IByteReader,
                         public IStreamMetadata,
                         public ISeekableReader,
                         public ILocalPath {
public:
  musicd::Result<std::size_t, ByteIoError> read(ByteSpan buffer) override {
    if (buffer.empty() || offset_ > 0) {
      return musicd::Result<std::size_t, ByteIoError>::success(0);
    }
    offset_ = 1;
    return musicd::Result<std::size_t, ByteIoError>::success(0);
  }

  StreamInfo info() const override {
    StreamInfo info;
    info.mime_type = "audio/mpeg";
    info.size_bytes = 42;
    info.seekable = true;
    info.etag = "etag";
    return info;
  }

  musicd::Status prepare() override {
    prepared_ = true;
    return musicd::Status::success();
  }

  musicd::Result<void, ByteIoError> seek(std::int64_t offset) override {
    if (offset < 0) {
      return musicd::Result<void, ByteIoError>::failure(
          ByteIoError::InvalidArgument);
    }
    return musicd::Result<void, ByteIoError>::success();
  }

  std::optional<std::string> local_path() const override {
    return std::string("/tmp/x.mp3");
  }

  bool prepared() const { return prepared_; }

private:
  bool prepared_ = false;
  int offset_ = 0;
};

// 每次最多接受 max_chunk 字节，验证 writer 的部分写契约。
class MemoryWriter final : public IByteWriter {
public:
  MemoryWriter(std::size_t max_chunk, bool *destroyed_without_finish)
      : max_chunk_(max_chunk),
        destroyed_without_finish_(destroyed_without_finish) {}

  ~MemoryWriter() override {
    if (!finished_ && destroyed_without_finish_ != nullptr) {
      *destroyed_without_finish_ = true;
    }
  }

  musicd::Result<std::size_t, ByteIoError> write(ConstByteSpan buffer) override {
    if (finished_) {
      return musicd::Result<std::size_t, ByteIoError>::failure(
          ByteIoError::Closed);
    }
    const std::size_t count = std::min(max_chunk_, buffer.size());
    written_.append(reinterpret_cast<const char *>(buffer.data()), count);
    return musicd::Result<std::size_t, ByteIoError>::success(count);
  }

  musicd::Result<void, ByteIoError> finish() override {
    finished_ = true;
    return musicd::Result<void, ByteIoError>::success();
  }

  const std::string &written() const { return written_; }

private:
  std::size_t max_chunk_ = 1;
  bool *destroyed_without_finish_ = nullptr;
  bool finished_ = false;
  std::string written_;
};

std::string readAll(IByteReader &reader) {
  std::string out;
  std::vector<std::byte> buffer(7);
  for (;;) {
    auto chunk = reader.read(ByteSpan(buffer.data(), buffer.size()));
    EXPECT_TRUE(chunk.ok()) << static_cast<int>(chunk.error());
    if (!chunk.ok()) {
      return out;
    }
    if (chunk.value() == 0) {
      return out;
    }
    out.append(reinterpret_cast<const char *>(buffer.data()), chunk.value());
  }
}

TEST(ByteIoTest, ByteSpanCoversArrayVectorAndEmpty) {
  std::byte raw[4] = {std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
  const ByteSpan from_array(raw);
  EXPECT_EQ(from_array.size(), 4u);
  EXPECT_FALSE(from_array.empty());

  std::vector<std::byte> storage(3);
  const ByteSpan from_vector(storage);
  EXPECT_EQ(from_vector.size(), 3u);
  EXPECT_EQ(from_vector.data(), storage.data());

  const ConstByteSpan empty(nullptr, 0);
  EXPECT_TRUE(empty.empty());
  EXPECT_EQ(empty.size(), 0u);
}

TEST(ByteIoTest, EmptyBufferReturnsZero) {
  ChunkedReader reader("abc", 1);
  std::byte byte = std::byte{0};
  auto result = reader.read(ByteSpan(&byte, 0));
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(result.value(), 0u);
}

TEST(ByteIoTest, ShortReadsRequireCallerLoop) {
  ChunkedReader reader("abcdefghij", 3);
  std::vector<std::byte> buffer(10);
  auto first = reader.read(ByteSpan(buffer.data(), buffer.size()));
  ASSERT_TRUE(first.ok());
  EXPECT_EQ(first.value(), 3u);

  EXPECT_EQ(readAll(reader), "defghij");
}

TEST(ByteIoTest, ZeroMeansEof) {
  ChunkedReader reader("abc", 2);
  EXPECT_EQ(readAll(reader), "abc");
  std::byte byte = std::byte{0};
  auto at_eof = reader.read(ByteSpan(&byte, 1));
  ASSERT_TRUE(at_eof.ok());
  EXPECT_EQ(at_eof.value(), 0u);
}

TEST(ByteIoTest, ReadErrorPropagates) {
  FailingReader reader(ByteIoError::Disconnected);
  std::byte byte = std::byte{0};
  auto result = reader.read(ByteSpan(&byte, 1));
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error(), ByteIoError::Disconnected);
}

TEST(ByteIoTest, AbortIsIdempotentAndCrossThreadSafe) {
  ChunkedReader reader("abc", 1);
  std::thread first([&reader] { reader.abort(); });
  std::thread second([&reader] { reader.abort(); });
  first.join();
  second.join();
  reader.abort();

  std::byte byte = std::byte{0};
  auto result = reader.read(ByteSpan(&byte, 1));
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error(), ByteIoError::Aborted);
}

TEST(ByteIoTest, CapabilityQueriesReturnNullWhenUnsupported) {
  PlainReader plain;
  EXPECT_EQ(as_stream_metadata(&plain), nullptr);
  EXPECT_EQ(as_seekable(&plain), nullptr);
  EXPECT_EQ(as_local_path(&plain), nullptr);
}

TEST(ByteIoTest, CapabilityQueriesReturnImplementedInterfaces) {
  FullReader full;
  auto *metadata = as_stream_metadata(&full);
  ASSERT_NE(metadata, nullptr);
  EXPECT_TRUE(metadata->prepare().ok());
  EXPECT_TRUE(full.prepared());
  EXPECT_EQ(metadata->info().size_bytes, 42);

  auto *seekable = as_seekable(&full);
  ASSERT_NE(seekable, nullptr);
  EXPECT_TRUE(seekable->seek(0).ok());
  EXPECT_FALSE(seekable->seek(-1).ok());

  auto *local = as_local_path(&full);
  ASSERT_NE(local, nullptr);
  ASSERT_TRUE(local->local_path().has_value());
  EXPECT_EQ(*local->local_path(), "/tmp/x.mp3");
}

TEST(ByteIoTest, WriterAcceptsPartialWritesAndLoops) {
  bool destroyed = false;
  MemoryWriter writer(2, &destroyed);
  const std::string payload = "abcdefg";
  std::size_t offset = 0;
  while (offset < payload.size()) {
    const auto *data = reinterpret_cast<const std::byte *>(payload.data() + offset);
    auto written = writer.write(ConstByteSpan(data, payload.size() - offset));
    ASSERT_TRUE(written.ok());
    ASSERT_GT(written.value(), 0u);
    offset += written.value();
  }
  ASSERT_TRUE(writer.finish().ok());
  EXPECT_EQ(writer.written(), payload);
  EXPECT_FALSE(destroyed);
}

TEST(ByteIoTest, WriterRejectsWriteAfterFinish) {
  bool destroyed = false;
  MemoryWriter writer(8, &destroyed);
  ASSERT_TRUE(writer.finish().ok());
  const std::byte byte = std::byte{1};
  auto result = writer.write(ConstByteSpan(&byte, 1));
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error(), ByteIoError::Closed);
  EXPECT_FALSE(destroyed);
}

TEST(ByteIoTest, WriterDestructorWithoutFinishSignalsAbort) {
  bool destroyed = false;
  {
    MemoryWriter writer(8, &destroyed);
    const std::string payload = "partial";
    auto written = writer.write(ConstByteSpan(
        reinterpret_cast<const std::byte *>(payload.data()), payload.size()));
    ASSERT_TRUE(written.ok());
  }
  EXPECT_TRUE(destroyed);
}

TEST(ByteIoTest, ByteIoErrorMapsToProjectError) {
  EXPECT_EQ(to_error(ByteIoError::InvalidArgument).code,
            musicd::ErrorCode::InvalidRequest);
  EXPECT_EQ(to_error(ByteIoError::Disconnected).code,
            musicd::ErrorCode::ProviderUnavailable);
  EXPECT_EQ(to_error(ByteIoError::Aborted).code,
            musicd::ErrorCode::Cancelled);
  EXPECT_EQ(to_error(ByteIoError::TooLarge).code,
            musicd::ErrorCode::Unsupported);
  EXPECT_EQ(to_error(ByteIoError::Io).code, musicd::ErrorCode::Internal);
  EXPECT_EQ(to_error(ByteIoError::Closed).code, musicd::ErrorCode::Internal);
}

} // namespace