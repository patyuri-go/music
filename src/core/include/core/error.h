#ifndef CORE_ERROR_H
#define CORE_ERROR_H

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace musicd {

// 跨 Lua 边界的枚举唯一数据源：X(枚举成员, 线上字符串)。
// 名称/解析映射与 Lua 注入表都从这里生成。
#define MUSICD_ERROR_CODE_TABLE(X)                                           \
  X(InvalidRequest, "invalid_request")                                       \
  X(NotFound, "not_found")                                                   \
  X(AuthRequired, "auth_required")                                           \
  X(PermissionDenied, "permission_denied")                                   \
  X(Unsupported, "unsupported")                                              \
  X(ProviderUnavailable, "provider_unavailable")                             \
  X(Timeout, "timeout")                                                      \
  X(RateLimited, "rate_limited")                                             \
  X(PlaybackExpired, "playback_expired")                                     \
  X(Conflict, "conflict")                                                    \
  X(Cancelled, "cancelled")                                                  \
  X(Internal, "internal")

#define MUSICD_RESTRICTION_CODE_TABLE(X)                                     \
  X(AuthRequired, "auth_required")                                           \
  X(PermissionDenied, "permission_denied")                                   \
  X(RegionBlocked, "region_blocked")                                         \
  X(VipRequired, "vip_required")                                             \
  X(CopyrightUnavailable, "copyright_unavailable")                           \
  X(AccountRestricted, "account_restricted")                                 \
  X(AgeRestricted, "age_restricted")                                         \
  X(QualityUnavailable, "quality_unavailable")                               \
  X(Unknown, "unknown")

enum class ErrorCode {
#define MUSICD_ERROR_CODE_ENUM_ENTRY(name, wire) name,
  MUSICD_ERROR_CODE_TABLE(MUSICD_ERROR_CODE_ENUM_ENTRY)
#undef MUSICD_ERROR_CODE_ENUM_ENTRY
};

enum class RestrictionCode {
#define MUSICD_RESTRICTION_CODE_ENUM_ENTRY(name, wire) name,
  MUSICD_RESTRICTION_CODE_TABLE(MUSICD_RESTRICTION_CODE_ENUM_ENTRY)
#undef MUSICD_RESTRICTION_CODE_ENUM_ENTRY
};

constexpr std::string_view error_code_name(ErrorCode code) noexcept {
  switch (code) {
#define MUSICD_ERROR_CODE_NAME_CASE(name, wire)                              \
  case ErrorCode::name:                                                     \
    return wire;
    MUSICD_ERROR_CODE_TABLE(MUSICD_ERROR_CODE_NAME_CASE)
#undef MUSICD_ERROR_CODE_NAME_CASE
  }
  return "internal";
}

constexpr std::string_view restriction_code_name(RestrictionCode code) noexcept {
  switch (code) {
#define MUSICD_RESTRICTION_CODE_NAME_CASE(name, wire)                        \
  case RestrictionCode::name:                                               \
    return wire;
    MUSICD_RESTRICTION_CODE_TABLE(MUSICD_RESTRICTION_CODE_NAME_CASE)
#undef MUSICD_RESTRICTION_CODE_NAME_CASE
  }
  return "unknown";
}

inline ErrorCode parse_error_code(std::string_view text) noexcept {
#define MUSICD_ERROR_CODE_PARSE_CASE(name, wire)                             \
  if (text == wire) {                                                        \
    return ErrorCode::name;                                                  \
  }
  MUSICD_ERROR_CODE_TABLE(MUSICD_ERROR_CODE_PARSE_CASE)
#undef MUSICD_ERROR_CODE_PARSE_CASE
  return ErrorCode::Internal;
}

inline RestrictionCode parse_restriction_code(std::string_view text) noexcept {
#define MUSICD_RESTRICTION_CODE_PARSE_CASE(name, wire)                       \
  if (text == wire) {                                                        \
    return RestrictionCode::name;                                            \
  }
  MUSICD_RESTRICTION_CODE_TABLE(MUSICD_RESTRICTION_CODE_PARSE_CASE)
#undef MUSICD_RESTRICTION_CODE_PARSE_CASE
  return RestrictionCode::Unknown;
}

struct Error {
  ErrorCode code = ErrorCode::Internal;
  std::string message;
  std::string library_id;
  std::string capability;
  bool retryable = false;
  std::optional<std::int64_t> retry_after;
  // 限制类失败（版权、地区、VIP、音质）与故障类失败是两件事：前者换源也没用，
  // 必须让门面能翻译成用户可读原因。只在限制类失败里填写。
  std::optional<RestrictionCode> restriction;
  std::string details;
  std::string internal_cause;

  static Error make(ErrorCode code, std::string message) {
    Error error;
    error.code = code;
    error.message = std::move(message);
    return error;
  }
};

template <typename T, typename E = Error> class Result {
public:
  static Result success(T value) { return Result(std::move(value)); }
  static Result failure(E error) { return Result(std::move(error)); }

  bool ok() const noexcept { return std::holds_alternative<T>(data_); }

  T &value() & { return std::get<T>(data_); }
  const T &value() const & { return std::get<T>(data_); }
  T &&value() && { return std::get<T>(std::move(data_)); }

  E &error() & { return std::get<E>(data_); }
  const E &error() const & { return std::get<E>(data_); }

private:
  explicit Result(T value) : data_(std::move(value)) {}
  explicit Result(E error) : data_(std::move(error)) {}

  std::variant<T, E> data_;
};

template <typename E> class Result<void, E> {
public:
  static Result success() { return Result{}; }
  static Result failure(E error) { return Result(std::move(error)); }

  bool ok() const noexcept { return !error_.has_value(); }

  E &error() & { return *error_; }
  const E &error() const & { return *error_; }

private:
  Result() = default;
  explicit Result(E error) : error_(std::move(error)) {}

  std::optional<E> error_;
};

using Status = Result<void, Error>;

} // namespace musicd

// 长期兼容层：既有代码仍写 media_library::Error/Result/Status。
namespace media_library {
using musicd::Error;
using musicd::ErrorCode;
using musicd::RestrictionCode;
using musicd::Result;
using musicd::Status;
using musicd::error_code_name;
using musicd::parse_error_code;
using musicd::parse_restriction_code;
using musicd::restriction_code_name;
} // namespace media_library

#endif // CORE_ERROR_H
