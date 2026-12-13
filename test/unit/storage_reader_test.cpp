// storage::HttpStorageReader 的单元测试。
//
// 用替换 opener 的测试缝断言 URL 拼装、实体 id 校验、超时取小和放弃判据，
// 不建立真实网络。

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "core/request_cancel.h"
#include "io/byte_io.h"
#include "storage/http_storage_reader.h"

namespace {

using musicd::RequestCancel;
using musicd::Result;
using musicd::StopReason;
using musicd::io::IByteReader;
using storage::HttpStorageReader;
using storage::OpenOptions;
using storage::Options;

constexpr const char *kEntityId = "8f0c1a2b-3d4e-5f60-7a8b-9c0d1e2f3a4b";

// 每次 open 调用记录下来的参数，供断言。
struct OpenedCall {
  std::string locator;
  std::int64_t timeout_ms = 0;
  musicd::CancelHook abandon;
};

// 建立一个 opener：记录参数并返回成功，再附带一个空 reader。
// 返回 reader 为 nullptr 时调用方只是检查 Result::ok。
HttpStorageReader::StreamOpener recorder(std::vector<OpenedCall> &calls) {
  return [&calls](std::string locator, std::int64_t timeout_ms,
                  musicd::CancelHook abandon)
             -> Result<std::unique_ptr<IByteReader>> {
    calls.push_back(OpenedCall{std::move(locator), timeout_ms,
                               std::move(abandon)});
    return Result<std::unique_ptr<IByteReader>>::success(nullptr);
  };
}

Options test_options() {
  Options options;
  options.scheme = "https";
  options.host = "storage.example";
  options.port = 8443;
  options.timeout_ms = 1200;
  return options;
}

} // namespace

TEST(StorageReaderTest, BuildsContentUrlFromEntityId) {
  std::vector<OpenedCall> calls;
  const HttpStorageReader reader(test_options(), recorder(calls));

  auto opened = reader.open(kEntityId, OpenOptions{});
  ASSERT_TRUE(opened.ok());
  ASSERT_EQ(calls.size(), 1u);
  EXPECT_EQ(calls.front().locator,
            "https://storage.example:8443/api/entities/8f0c1a2b-3d4e-5f60-"
            "7a8b-9c0d1e2f3a4b/content");
}

TEST(StorageReaderTest, TrimsWhitespaceBeforeBuildingUrl) {
  std::vector<OpenedCall> calls;
  const HttpStorageReader reader(test_options(), recorder(calls));

  auto opened = reader.open(std::string("  ") + kEntityId + "\n",
                            OpenOptions{});
  ASSERT_TRUE(opened.ok());
  ASSERT_EQ(calls.size(), 1u);
  EXPECT_NE(calls.front().locator.find(std::string(kEntityId)), std::string::npos);
  EXPECT_EQ(calls.front().locator.find(' '), std::string::npos);
}

TEST(StorageReaderTest, RejectsEmptyEntityIdWithoutOpening) {
  std::vector<OpenedCall> calls;
  const HttpStorageReader reader(test_options(), recorder(calls));

  auto opened = reader.open("", OpenOptions{});
  ASSERT_FALSE(opened.ok());
  EXPECT_EQ(opened.error().code, musicd::ErrorCode::InvalidRequest);
  EXPECT_TRUE(calls.empty());
}

TEST(StorageReaderTest, RejectsMalformedEntityIdWithoutOpening) {
  std::vector<OpenedCall> calls;
  const HttpStorageReader reader(test_options(), recorder(calls));

  for (const char *id : {"not-a-uuid", "8f0c1a2b3d4e5f607a8b9c0d1e2f3a4b",
                         "8f0c1a2b-3d4e-5f60-7a8b-9c0d1e2f3a4z"}) {
    auto opened = reader.open(id, OpenOptions{});
    ASSERT_FALSE(opened.ok()) << id;
    EXPECT_EQ(opened.error().code, musicd::ErrorCode::InvalidRequest) << id;
  }
  EXPECT_TRUE(calls.empty());
}

TEST(StorageReaderTest, UsesConfiguredTimeoutWithoutCancel) {
  std::vector<OpenedCall> calls;
  const HttpStorageReader reader(test_options(), recorder(calls));

  auto opened = reader.open(kEntityId, OpenOptions{});
  ASSERT_TRUE(opened.ok());
  ASSERT_EQ(calls.size(), 1u);
  EXPECT_EQ(calls.front().timeout_ms, 1200);
  EXPECT_FALSE(calls.front().abandon);
}

TEST(StorageReaderTest, UsesConfiguredTimeoutWhenCancelHasNoDeadline) {
  std::vector<OpenedCall> calls;
  const HttpStorageReader reader(test_options(), recorder(calls));
  auto cancel = std::make_shared<RequestCancel>();

  auto opened = reader.open(kEntityId, OpenOptions{cancel});
  ASSERT_TRUE(opened.ok());
  ASSERT_EQ(calls.size(), 1u);
  EXPECT_EQ(calls.front().timeout_ms, 1200);
  ASSERT_TRUE(calls.front().abandon);
  EXPECT_FALSE(calls.front().abandon());
}

TEST(StorageReaderTest, TakesSmallerOfConfiguredAndRemainingDeadline) {
  std::vector<OpenedCall> calls;
  const HttpStorageReader reader(test_options(), recorder(calls));
  auto cancel = std::make_shared<RequestCancel>(musicd::monotonic_ms() + 200);

  auto opened = reader.open(kEntityId, OpenOptions{cancel});
  ASSERT_TRUE(opened.ok());
  ASSERT_EQ(calls.size(), 1u);
  EXPECT_LE(calls.front().timeout_ms, 200);
  EXPECT_GE(calls.front().timeout_ms, 1);
}

TEST(StorageReaderTest, ClampsExpiredDeadlineToOneMillisecond) {
  std::vector<OpenedCall> calls;
  const HttpStorageReader reader(test_options(), recorder(calls));
  auto cancel = std::make_shared<RequestCancel>(musicd::monotonic_ms() - 50);

  auto opened = reader.open(kEntityId, OpenOptions{cancel});
  ASSERT_TRUE(opened.ok());
  ASSERT_EQ(calls.size(), 1u);
  EXPECT_EQ(calls.front().timeout_ms, 1);
}

TEST(StorageReaderTest, AbandonFollowsCancelToken) {
  std::vector<OpenedCall> calls;
  const HttpStorageReader reader(test_options(), recorder(calls));
  auto cancel = std::make_shared<RequestCancel>();

  auto opened = reader.open(kEntityId, OpenOptions{cancel});
  ASSERT_TRUE(opened.ok());
  ASSERT_EQ(calls.size(), 1u);
  ASSERT_TRUE(calls.front().abandon);
  EXPECT_FALSE(calls.front().abandon());

  cancel->cancel(StopReason::ClientGone);
  EXPECT_TRUE(calls.front().abandon());
}
