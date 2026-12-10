#ifndef IO_BYTE_IO_H
#define IO_BYTE_IO_H

#include "core/error.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace musicd::io {

// 字节层错误。刻意不复用 ErrorCode：读循环需要区分「EOF（0 字节）」「短读」
// 与「失败」，而 EOF 不是一个错误。
enum class ByteIoError {
  InvalidArgument,
  Io,
  Disconnected,
  Aborted,
  Closed,
  TooLarge,
};

constexpr std::string_view to_string(ByteIoError error) noexcept {
  switch (error) {
  case ByteIoError::InvalidArgument:
    return "invalid_argument";
  case ByteIoError::Io:
    return "io";
  case ByteIoError::Disconnected:
    return "disconnected";
  case ByteIoError::Aborted:
    return "aborted";
  case ByteIoError::Closed:
    return "closed";
  case ByteIoError::TooLarge:
    return "too_large";
  }
  return "io";
}

// 需要跨层上报时把字节错误翻成领域错误。字节层自身不依赖应用语义。
inline Error to_error(ByteIoError error) {
  switch (error) {
  case ByteIoError::InvalidArgument:
    return Error::make(ErrorCode::InvalidRequest, "invalid byte io argument");
  case ByteIoError::Disconnected:
    return Error::make(ErrorCode::ProviderUnavailable,
                       "byte stream disconnected");
  case ByteIoError::Aborted:
    return Error::make(ErrorCode::Cancelled, "byte stream aborted");
  case ByteIoError::TooLarge:
    return Error::make(ErrorCode::Unsupported, "byte stream too large");
  case ByteIoError::Io:
  case ByteIoError::Closed:
    break;
  }
  return Error::make(ErrorCode::Internal,
                     std::string("byte io: ") + std::string(to_string(error)));
}

// C++17 没有 std::span。这里只保留读循环真正需要的部分：指针 + 长度。
// 不提供 subspan 等额外能力，避免长成又一个半成品 span。
template <class T> class BasicByteSpan {
public:
  using element_type = T;
  using value_type = std::remove_cv_t<T>;
  using pointer = T *;
  using reference = T &;
  using iterator = T *;

  constexpr BasicByteSpan() noexcept = default;
  constexpr BasicByteSpan(pointer data, std::size_t size) noexcept
      : data_(data), size_(size) {}

  template <std::size_t N>
  constexpr BasicByteSpan(T (&array)[N]) noexcept : data_(array), size_(N) {}

  // 只接受可写字节 vector；右值禁止，避免 span 指向临时 vector 的缓冲区。
  template <class U = T,
            std::enable_if_t<std::is_same_v<U, std::byte>, int> = 0>
  BasicByteSpan(std::vector<std::byte> &bytes) noexcept
      : data_(bytes.data()), size_(bytes.size()) {}

  template <class U = T,
            std::enable_if_t<std::is_same_v<U, const std::byte>, int> = 0>
  BasicByteSpan(const std::vector<std::byte> &bytes) noexcept
      : data_(bytes.data()), size_(bytes.size()) {}

  BasicByteSpan(std::vector<std::byte> &&) = delete;
  BasicByteSpan(const std::vector<std::byte> &&) = delete;

  constexpr pointer data() const noexcept { return data_; }
  constexpr std::size_t size() const noexcept { return size_; }
  constexpr bool empty() const noexcept { return size_ == 0; }
  constexpr iterator begin() const noexcept { return data_; }
  constexpr iterator end() const noexcept {
    return size_ == 0 ? data_ : data_ + size_;
  }

private:
  pointer data_ = nullptr;
  std::size_t size_ = 0;
};

using ByteSpan = BasicByteSpan<std::byte>;
using ConstByteSpan = BasicByteSpan<const std::byte>;

// 流元信息。size_bytes < 0 表示长度未知；etag 为空表示未知，不表示未变化。
struct StreamInfo {
  std::string mime_type;
  std::int64_t size_bytes = -1;
  bool seekable = false;
  std::optional<std::string> etag;
};

// 顺序字节读。只承诺单线程顺序读：一个实例同一时刻只应由一个线程读。
//
// read() 返回本次实际读到的字节数，允许短读，调用方必须循环；
// 返回 0 表示 EOF；buffer 为空时返回 0。abort() 幂等、可从任意线程调用，
// abort 之后的 read() 应返回 ByteIoError::Aborted。
class IByteReader {
public:
  virtual ~IByteReader() = default;

  IByteReader(const IByteReader &) = delete;
  IByteReader &operator=(const IByteReader &) = delete;
  IByteReader(IByteReader &&) = delete;
  IByteReader &operator=(IByteReader &&) = delete;

  virtual Result<std::size_t, ByteIoError> read(ByteSpan buffer) = 0;
  virtual void abort() noexcept {}

protected:
  IByteReader() = default;
};

// 元信息与惰性连接探测。远端流在第一次 read 前可能不知道长度，HTTP 层需要
// prepare() 先把长度确定下来；本地文件直接返回成功。
class IStreamMetadata {
public:
  virtual ~IStreamMetadata() = default;

  virtual StreamInfo info() const = 0;
  virtual Status prepare() = 0;
};

// 绝对偏移 seek。offset < 0 返回 InvalidArgument；允许 seek 到末尾之后，
// 后续 read 返回 0（EOF）。
class ISeekableReader {
public:
  virtual ~ISeekableReader() = default;

  virtual Result<void, ByteIoError> seek(std::int64_t offset) = 0;
};

// 本地文件路径；HTTP 层可以据此零拷贝响应，远端流不支持。
class ILocalPath {
public:
  virtual ~ILocalPath() = default;

  virtual std::optional<std::string> local_path() const = 0;
};

class IByteWriter {
public:
  virtual ~IByteWriter() = default;

  IByteWriter(const IByteWriter &) = delete;
  IByteWriter &operator=(const IByteWriter &) = delete;
  IByteWriter(IByteWriter &&) = delete;
  IByteWriter &operator=(IByteWriter &&) = delete;

  // 允许部分写，调用方循环。buffer 非空却返回 0 应视为错误。
  virtual Result<std::size_t, ByteIoError> write(ConstByteSpan buffer) = 0;

  // 幂等。成功 finish 之后再 write 返回 ByteIoError::Closed。
  virtual Result<void, ByteIoError> finish() = 0;

protected:
  IByteWriter() = default;
};

// 能力查询。工厂返回基础接口，调用方显式询问自己需要的能力；
// 不支持时返回 nullptr，由调用方决定报错还是降级。
inline IStreamMetadata *as_stream_metadata(IByteReader *reader) noexcept {
  return dynamic_cast<IStreamMetadata *>(reader);
}
inline const IStreamMetadata *
as_stream_metadata(const IByteReader *reader) noexcept {
  return dynamic_cast<const IStreamMetadata *>(reader);
}

inline ISeekableReader *as_seekable(IByteReader *reader) noexcept {
  return dynamic_cast<ISeekableReader *>(reader);
}
inline const ISeekableReader *as_seekable(const IByteReader *reader) noexcept {
  return dynamic_cast<const ISeekableReader *>(reader);
}

inline ILocalPath *as_local_path(IByteReader *reader) noexcept {
  return dynamic_cast<ILocalPath *>(reader);
}
inline const ILocalPath *as_local_path(const IByteReader *reader) noexcept {
  return dynamic_cast<const ILocalPath *>(reader);
}

} // namespace musicd::io

#endif // IO_BYTE_IO_H