// 缓存库步骤 1-3 的单元测试：descriptor/key、DB schema、CacheObject、
// tee 流、refcount 与 GC。
//
// 只使用每个用例自己的临时目录与临时 SQLite 文件；不读 config、不连主库、
// 不访问网络。

#include "db/db.h"
#include "cache/cache_descriptor.h"
#include "cache/cache_library.h"
#include "cache/sha256.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <unistd.h>

namespace {

namespace fs = std::filesystem;

using musicd::io::ByteIoError;
using musicd::io::ByteSpan;
using musicd::io::IByteReader;
using musicd::io::ISeekableReader;
using musicd::io::IStreamMetadata;
using musicd::io::StreamInfo;
using media_library::CacheLibrary;
using media_library::CacheLibraryOptions;
using media_library::CacheObject;
using media_library::ErrorCode;
using media_library::ImageCacheDescriptor;
using media_library::Overwrite;
using media_library::Result;
using media_library::SourceFactory;
using media_library::Status;

class TempCacheDir {
public:
  TempCacheDir() {
    static std::atomic<int> counter{0};
    path_ = fs::temp_directory_path() /
            ("musicd_cache_test_" + std::to_string(::getpid()) + "_" +
             std::to_string(counter.fetch_add(1)));
    std::error_code ec;
    fs::remove_all(path_, ec);
    fs::create_directories(path_, ec);
  }

  ~TempCacheDir() {
    std::error_code ec;
    fs::remove_all(path_, ec);
  }

  TempCacheDir(const TempCacheDir &) = delete;
  TempCacheDir &operator=(const TempCacheDir &) = delete;

  const fs::path &path() const { return path_; }

private:
  fs::path path_;
};

struct SourceProbe {
  bool factory_called = false;
  bool cancelled = false;
  int factory_calls = 0;
};

// 可控的内存字节流：用来模拟已知/未知长度、seek、读错误与取消。
class MemoryStream final : public IByteReader,
                           public IStreamMetadata,
                           public ISeekableReader {
public:
  MemoryStream(std::string data, std::string mime_type, bool seekable,
               bool report_size, std::int64_t fail_after,
               std::shared_ptr<SourceProbe> probe)
      : data_(std::move(data)), mime_type_(std::move(mime_type)),
        seekable_(seekable), report_size_(report_size),
        fail_after_(fail_after), probe_(std::move(probe)) {}

  StreamInfo info() const override {
    StreamInfo info;
    info.mime_type = mime_type_;
    info.size_bytes =
        report_size_ ? static_cast<std::int64_t>(data_.size()) : -1;
    info.seekable = seekable_;
    return info;
  }

  musicd::Status prepare() override {
    return musicd::Status::success();
  }

  Result<std::size_t, ByteIoError> read(ByteSpan buffer) override {
    if (aborted_) {
      return Result<std::size_t, ByteIoError>::failure(ByteIoError::Aborted);
    }
    if (fail_after_ >= 0 &&
        offset_ >= static_cast<std::size_t>(fail_after_)) {
      return Result<std::size_t, ByteIoError>::failure(ByteIoError::Io);
    }
    if (buffer.empty() || offset_ >= data_.size()) {
      return Result<std::size_t, ByteIoError>::success(0);
    }
    std::size_t count =
        std::min(buffer.size(), data_.size() - static_cast<std::size_t>(offset_));
    if (fail_after_ >= 0) {
      const std::size_t remaining =
          static_cast<std::size_t>(fail_after_) - offset_;
      count = std::min(count, remaining);
    }
    std::memcpy(buffer.data(), data_.data() + offset_, count);
    offset_ += count;
    return Result<std::size_t, ByteIoError>::success(count);
  }

  Result<void, ByteIoError> seek(std::int64_t offset) override {
    if (offset < 0 || static_cast<std::size_t>(offset) > data_.size()) {
      return Result<void, ByteIoError>::failure(ByteIoError::InvalidArgument);
    }
    if (!seekable_ && offset != 0) {
      return Result<void, ByteIoError>::failure(ByteIoError::InvalidArgument);
    }
    offset_ = static_cast<std::size_t>(offset);
    return Result<void, ByteIoError>::success();
  }

  void abort() noexcept override {
    aborted_ = true;
    if (probe_) {
      probe_->cancelled = true;
    }
  }

private:
  std::string data_;
  std::string mime_type_;
  bool seekable_ = true;
  bool report_size_ = true;
  std::int64_t fail_after_ = -1;
  std::size_t offset_ = 0;
  bool aborted_ = false;
  std::shared_ptr<SourceProbe> probe_;
};

SourceFactory sourceFactory(std::string data,
                            std::string mime_type = "image/png",
                            bool seekable = true, bool report_size = true,
                            std::int64_t fail_after = -1,
                            std::shared_ptr<SourceProbe> probe = nullptr) {
  return [data = std::move(data), mime_type = std::move(mime_type), seekable,
          report_size, fail_after, probe]()
             -> Result<std::unique_ptr<IByteReader>> {
    if (probe) {
      probe->factory_called = true;
      ++probe->factory_calls;
    }
    return Result<std::unique_ptr<IByteReader>>::success(
        std::make_unique<MemoryStream>(data, mime_type, seekable, report_size,
                                       fail_after, probe));
  };
}

void writeFile(const fs::path &path, const std::string &content) {
  std::ofstream out(path, std::ios::binary);
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string readFile(const fs::path &path) {
  std::ifstream in(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in),
                     std::istreambuf_iterator<char>());
}

bool writeString(CacheObject &object, const std::string &content) {
  return object
      .write(reinterpret_cast<const std::byte *>(content.data()),
             content.size())
      .ok();
}

bool readAll(IByteReader &stream, std::string &out) {
  out.clear();
  std::vector<std::byte> buffer(4096);
  while (true) {
    auto chunk = stream.read(ByteSpan(buffer.data(), buffer.size()));
    if (!chunk.ok()) {
      return false;
    }
    if (chunk.value() == 0) {
      return true;
    }
    out.append(reinterpret_cast<const char *>(buffer.data()), chunk.value());
  }
}

Result<void, ByteIoError> seekTo(IByteReader &stream, std::int64_t offset) {
  ISeekableReader *seekable = musicd::io::as_seekable(&stream);
  if (seekable == nullptr) {
    return Result<void, ByteIoError>::failure(ByteIoError::InvalidArgument);
  }
  return seekable->seek(offset);
}

std::size_t countRegularFiles(const fs::path &dir) {
  std::size_t count = 0;
  std::error_code ec;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end;
       it.increment(ec)) {
    std::error_code file_ec;
    if (it->is_regular_file(file_ec) && !file_ec) {
      ++count;
    }
  }
  return count;
}

std::size_t countRegularFilesRecursive(const fs::path &dir) {
  std::size_t count = 0;
  std::error_code ec;
  for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end;
       it.increment(ec)) {
    std::error_code file_ec;
    if (it->is_regular_file(file_ec) && !file_ec) {
      ++count;
    }
  }
  return count;
}

// 内容寻址缓存：文件表按内容 SHA-256 一行，descriptor 表指向它。
void insertFileRow(const fs::path &database_path,
                   const std::string &content_sha256,
                   const std::string &cache_file, std::int64_t bytes,
                   std::int64_t created_at, std::int64_t last_hit_at) {
  auto session = db::openSqliteSession(database_path.string());
  session->execute(
      "INSERT INTO cache_files(content_sha256, cache_file, bytes, "
      "created_at, last_hit_at) VALUES(?, ?, ?, ?, ?)",
      {content_sha256, cache_file, bytes, created_at, last_hit_at});
}

void insertDescriptorRow(const fs::path &database_path,
                         const ImageCacheDescriptor &desc,
                         const std::string &mime_type,
                         const std::string &content_sha256,
                         std::int64_t created_at) {
  auto session = db::openSqliteSession(database_path.string());
  session->execute(
      "INSERT INTO cache_descriptors(key, type, mime_type, content_sha256, "
      "created_at) VALUES(?, ?, ?, ?, ?)",
      {media_library::image_cache_key(desc),
       std::string(media_library::kImageCacheType), mime_type,
       content_sha256, created_at});
}

// 便捷插入：用 cache_file 的哈希当内容哈希，文件行 + descriptor 行一起写。
std::string insertEntry(const fs::path &database_path,
                        const ImageCacheDescriptor &desc,
                        const std::string &cache_file, std::int64_t bytes,
                        const std::string &mime_type, std::int64_t created_at,
                        std::int64_t last_hit_at) {
  const std::string content_sha = media_library::sha256_hex(cache_file);
  insertFileRow(database_path, content_sha, cache_file, bytes, created_at,
                last_hit_at);
  insertDescriptorRow(database_path, desc, mime_type, content_sha, created_at);
  return content_sha;
}

struct StoredEntry {
  std::string cache_file;
  std::int64_t bytes = 0;
  std::string mime_type;
  std::string content_sha256;
};

std::optional<StoredEntry> loadEntry(const fs::path &database_path,
                                     const ImageCacheDescriptor &desc) {
  auto session = db::openSqliteSession(database_path.string());
  const auto rows = session->query(
      "SELECT f.cache_file, f.bytes, d.mime_type, f.content_sha256 "
      "FROM cache_descriptors d JOIN cache_files f "
      "ON f.content_sha256 = d.content_sha256 WHERE d.key=?",
      {media_library::image_cache_key(desc)});
  if (rows.rows.empty()) {
    return std::nullopt;
  }
  StoredEntry entry;
  entry.cache_file = std::get<std::string>(rows.rows.front().at(0).value);
  entry.bytes = std::get<std::int64_t>(rows.rows.front().at(1).value);
  entry.mime_type = std::get<std::string>(rows.rows.front().at(2).value);
  entry.content_sha256 = std::get<std::string>(rows.rows.front().at(3).value);
  return entry;
}

std::int64_t rowCount(const fs::path &database_path) {
  auto session = db::openSqliteSession(database_path.string());
  const auto rows = session->query("SELECT COUNT(*) FROM cache_files");
  return rows.rows.empty()
             ? -1
             : std::get<std::int64_t>(rows.rows.front().at(0).value);
}

std::int64_t descriptorCount(const fs::path &database_path) {
  auto session = db::openSqliteSession(database_path.string());
  const auto rows = session->query("SELECT COUNT(*) FROM cache_descriptors");
  return rows.rows.empty()
             ? -1
             : std::get<std::int64_t>(rows.rows.front().at(0).value);
}

void recreateSchema(const fs::path &database_path) {
  auto session = db::openSqliteSession(database_path.string());
  session->exec("CREATE TABLE IF NOT EXISTS cache_files ("
                "content_sha256 TEXT PRIMARY KEY,"
                "cache_file TEXT NOT NULL,"
                "bytes INTEGER NOT NULL,"
                "created_at INTEGER NOT NULL,"
                "last_hit_at INTEGER NOT NULL)");
  session->exec("CREATE TABLE IF NOT EXISTS cache_descriptors ("
                "key TEXT PRIMARY KEY,"
                "type TEXT NOT NULL,"
                "mime_type TEXT NOT NULL DEFAULT '',"
                "content_sha256 TEXT NOT NULL,"
                "created_at INTEGER NOT NULL,"
                "etag TEXT NOT NULL DEFAULT '',"
                "invalid INTEGER NOT NULL DEFAULT 0,"
                "validated_at INTEGER NOT NULL DEFAULT 0)");
  session->exec("CREATE INDEX IF NOT EXISTS idx_cache_files_hit "
                "ON cache_files(last_hit_at)");
  session->exec("CREATE INDEX IF NOT EXISTS idx_cache_descriptors_file "
                "ON cache_descriptors(content_sha256)");
}

bool commitViaOpen(CacheLibrary &library, const ImageCacheDescriptor &desc,
                   const std::string &data, const std::string &mime_type) {
  auto opened = library.open(desc, sourceFactory(data), mime_type);
  if (!opened.ok()) {
    return false;
  }
  std::string content;
  return readAll(*opened.value(), content) && content == data;
}

std::shared_ptr<CacheObject> commitViaWriter(CacheLibrary &library,
                                             const ImageCacheDescriptor &desc,
                                             const std::string &data,
                                             const std::string &mime_type) {
  auto created = library.create(desc, Overwrite::Yes);
  if (!created.ok()) {
    return nullptr;
  }
  std::shared_ptr<CacheObject> object = created.value();
  if (!writeString(*object, data)) {
    return nullptr;
  }
  if (!object->commit(mime_type, "").ok()) {
    return nullptr;
  }
  return object;
}

bool isLowercaseHex(const std::string &text) {
  for (const unsigned char c : text) {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
      return false;
    }
  }
  return true;
}

} // namespace

TEST(Sha256Test, MatchesKnownVectors) {
  EXPECT_EQ(media_library::sha256_hex(""),
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b8"
            "55");
  EXPECT_EQ(media_library::sha256_hex("abc"),
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015"
            "ad");
}

TEST(ImageCacheDescriptorTest, KeyIsStableLowercaseHex) {
  const ImageCacheDescriptor desc{"album:42", "primary"};
  const std::string key = media_library::image_cache_key(desc);

  EXPECT_EQ(key.size(), 64u);
  EXPECT_TRUE(isLowercaseHex(key));
  EXPECT_EQ(key, media_library::image_cache_key(desc));
  EXPECT_EQ(key,
            "912ec3987766fe38015475357d9ce4066005551404bdef980f0ce5dba979c9f8");
  EXPECT_EQ(std::string(media_library::kImageCacheType), "image");
}

TEST(ImageCacheDescriptorTest, KeySeparatesArtworkSizes) {
  const ImageCacheDescriptor plain{"album:42", "primary"};
  ImageCacheDescriptor small = plain;
  small.width = 200;
  small.height = 200;
  ImageCacheDescriptor small_again = plain;
  small_again.width = 200;
  small_again.height = 200;
  ImageCacheDescriptor wide = plain;
  wide.width = 300;
  wide.height = 200;

  const std::string plain_key = media_library::image_cache_key(plain);
  const std::string small_key = media_library::image_cache_key(small);
  const std::string wide_key = media_library::image_cache_key(wide);

  EXPECT_NE(small_key, plain_key);
  EXPECT_NE(wide_key, small_key);
  EXPECT_EQ(small_key, media_library::image_cache_key(small_again));
  // 只有单独一边时尺寸不参与 key：宽度缺失的成对语义不成立。
  ImageCacheDescriptor one_side = plain;
  one_side.width = 200;
  EXPECT_EQ(media_library::image_cache_key(one_side), plain_key);
}

TEST(ImageCacheDescriptorTest, KeyChangesWithResourceAndVariant) {
  const std::string base =
      media_library::image_cache_key({"album:42", "primary"});

  EXPECT_NE(base, media_library::image_cache_key({"album:43", "primary"}));
  EXPECT_NE(base, media_library::image_cache_key({"album:42", "front"}));
  EXPECT_NE(media_library::image_cache_key({"album:42", "front"}),
            media_library::image_cache_key({"album:42", "back"}));
}

TEST(ImageCacheDescriptorTest, KeyIsTypeSeparated) {
  const ImageCacheDescriptor desc{"album:42", "primary"};
  EXPECT_EQ(media_library::image_cache_key(desc),
            media_library::sha256_hex("image|album:42|primary"));
  EXPECT_NE(media_library::image_cache_key(desc),
            media_library::sha256_hex("audio|album:42|primary"));
}

TEST(CacheLibraryDbTest, InitCreatesSchema) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  EXPECT_EQ(library.database_path(), dir.path() / "cache.db");
  ASSERT_TRUE(fs::is_regular_file(library.database_path()));

  auto session = db::openSqliteSession(library.database_path().string());
  const auto files_table = session->query(
      "SELECT name FROM sqlite_master WHERE type='table' "
      "AND name='cache_files'");
  ASSERT_EQ(files_table.rows.size(), 1u);
  const auto descriptors_table = session->query(
      "SELECT name FROM sqlite_master WHERE type='table' "
      "AND name='cache_descriptors'");
  ASSERT_EQ(descriptors_table.rows.size(), 1u);

  const auto columns = session->query("PRAGMA table_info(cache_files)");
  ASSERT_EQ(columns.rows.size(), 5u);
  const std::vector<std::string> expected = {
      "content_sha256", "cache_file", "bytes", "created_at", "last_hit_at",
  };
  for (std::size_t i = 0; i < expected.size(); ++i) {
    EXPECT_EQ(std::get<std::string>(columns.rows[i].at(1).value), expected[i]);
  }

  const auto descriptor_columns =
      session->query("PRAGMA table_info(cache_descriptors)");
  ASSERT_EQ(descriptor_columns.rows.size(), 8u);
  const std::vector<std::string> descriptor_expected = {
      "key",         "type",     "mime_type",    "content_sha256",
      "created_at",  "etag",     "invalid",      "validated_at",
  };
  for (std::size_t i = 0; i < descriptor_expected.size(); ++i) {
    EXPECT_EQ(std::get<std::string>(descriptor_columns.rows[i].at(1).value),
              descriptor_expected[i]);
  }

  const auto indexes = session->query(
      "SELECT name FROM sqlite_master WHERE type='index' "
      "AND name LIKE 'idx_cache_%'");
  EXPECT_EQ(indexes.rows.size(), 2u);

  EXPECT_EQ(library.stats().entries, 0u);
  EXPECT_EQ(library.stats().bytes, 0u);
}

TEST(CacheLibraryDbTest, InitIsIdempotent) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary first(options);
  std::string error;
  ASSERT_TRUE(first.init(error)) << error;
  EXPECT_TRUE(first.ready());
  ASSERT_TRUE(first.init(error)) << error;

  CacheLibrary second(options);
  ASSERT_TRUE(second.init(error)) << error;
  EXPECT_EQ(second.database_path(), first.database_path());
}

TEST(CacheLibraryDbTest, InitAcceptsExplicitDatabasePath) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path() / "files";
  options.database_path = dir.path() / "db" / "custom.db";

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  EXPECT_TRUE(fs::is_regular_file(options.database_path));
  EXPECT_FALSE(fs::exists(options.directory / "cache.db"));
}

TEST(CacheLibraryDbTest, DisabledLibraryBypassesCacheWithoutCreatingDb) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.enabled = false;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;
  EXPECT_TRUE(library.ready());
  EXPECT_FALSE(library.enabled());
  EXPECT_FALSE(fs::exists(library.database_path()));

  const ImageCacheDescriptor desc{"owner:7", "primary"};
  auto opened = library.open(desc, sourceFactory("raw-bytes"),
                             "image/png");
  ASSERT_TRUE(opened.ok()) << opened.error().message;
  EXPECT_EQ(musicd::io::as_local_path(opened.value().get()), nullptr);
  std::string content;
  ASSERT_TRUE(readAll(*opened.value(), content));
  EXPECT_EQ(content, "raw-bytes");

  auto miss = library.match(desc);
  ASSERT_FALSE(miss.ok());
  EXPECT_EQ(miss.error().code, ErrorCode::NotFound);

  auto created = library.create(desc, Overwrite::No);
  ASSERT_FALSE(created.ok());
  EXPECT_EQ(created.error().code, ErrorCode::Unsupported);
}

TEST(CacheObjectTest, CommitPublishesVersionedFileAndCleansTemp) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor desc{"owner:7", "primary"};
  auto created = library.create(desc, Overwrite::No);
  ASSERT_TRUE(created.ok()) << created.error().message;
  std::shared_ptr<CacheObject> object = created.value();
  EXPECT_EQ(object->key(), media_library::image_cache_key(desc));
  EXPECT_EQ(object->type(), "image");
  EXPECT_EQ(object->size(), 0);
  EXPECT_FALSE(object->path().has_value());

  ASSERT_TRUE(writeString(*object, "hello"));
  EXPECT_EQ(object->size(), 5);
  EXPECT_EQ(countRegularFiles(dir.path() / "tmp"), 1u);

  ASSERT_TRUE(object->commit("image/png", "").ok());
  EXPECT_EQ(object->size(), 5);
  EXPECT_EQ(object->mime_type(), "image/png");
  ASSERT_TRUE(object->path().has_value());
  const fs::path cache_file(*object->path());
  EXPECT_TRUE(fs::is_regular_file(cache_file));
  EXPECT_EQ(readFile(cache_file), "hello");
  EXPECT_EQ(countRegularFiles(dir.path() / "tmp"), 0u);

  auto read = object->open_read();
  ASSERT_TRUE(read.ok()) << read.error().message;
  std::string content;
  ASSERT_TRUE(readAll(*read.value(), content));
  EXPECT_EQ(content, "hello");
  EXPECT_EQ(musicd::io::as_local_path(read.value().get()), nullptr);

  const auto entry = loadEntry(library.database_path(), desc);
  ASSERT_TRUE(entry.has_value());
  EXPECT_EQ(entry->cache_file, cache_file.string());
  EXPECT_EQ(entry->bytes, 5);
  EXPECT_EQ(entry->mime_type, "image/png");
}

TEST(CacheObjectTest, CommitIsIdempotent) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor desc{"owner:7", "primary"};
  auto created = library.create(desc, Overwrite::No);
  ASSERT_TRUE(created.ok()) << created.error().message;
  std::shared_ptr<CacheObject> object = created.value();
  ASSERT_TRUE(writeString(*object, "abc"));
  ASSERT_TRUE(object->commit("image/png", "").ok());
  const std::string path = *object->path();

  ASSERT_TRUE(object->commit("image/webp", "").ok());
  EXPECT_EQ(*object->path(), path);
  EXPECT_EQ(object->mime_type(), "image/png");
  EXPECT_EQ(rowCount(library.database_path()), 1);
  const auto entry = loadEntry(library.database_path(), desc);
  ASSERT_TRUE(entry.has_value());
  EXPECT_EQ(entry->cache_file, path);
  EXPECT_EQ(entry->mime_type, "image/png");
}

TEST(CacheObjectTest, WriteAfterCommitFails) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor desc{"owner:7", "primary"};
  auto object = commitViaWriter(library, desc, "abc", "image/png");
  ASSERT_NE(object, nullptr);

  EXPECT_FALSE(writeString(*object, "more"));
  EXPECT_EQ(readFile(*object->path()), "abc");
}

TEST(CacheObjectTest, AbortRemovesTempAndDoesNotPublish) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor desc{"owner:7", "primary"};
  auto created = library.create(desc, Overwrite::No);
  ASSERT_TRUE(created.ok()) << created.error().message;
  std::shared_ptr<CacheObject> object = created.value();
  ASSERT_TRUE(writeString(*object, "abc"));
  EXPECT_EQ(countRegularFiles(dir.path() / "tmp"), 1u);

  object->abort();
  EXPECT_EQ(countRegularFiles(dir.path() / "tmp"), 0u);
  EXPECT_FALSE(object->path().has_value());
  EXPECT_EQ(rowCount(library.database_path()), 0);
  EXPECT_FALSE(object->open_read().ok());
}

TEST(CacheObjectTest, DestructorRemovesUncommittedTemp) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor desc{"owner:7", "primary"};
  {
    auto created = library.create(desc, Overwrite::No);
    ASSERT_TRUE(created.ok()) << created.error().message;
    std::shared_ptr<CacheObject> object = created.value();
    ASSERT_TRUE(writeString(*object, "abc"));
    EXPECT_EQ(countRegularFiles(dir.path() / "tmp"), 1u);
  }
  EXPECT_EQ(countRegularFiles(dir.path() / "tmp"), 0u);
  EXPECT_EQ(rowCount(library.database_path()), 0);
}

TEST(CacheObjectTest, CommitConflictWithLiveReaderThenRetry) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor desc{"owner:7", "primary"};
  auto old_writer = commitViaWriter(library, desc, "old", "image/png");
  ASSERT_NE(old_writer, nullptr);
  const std::string old_path = *old_writer->path();
  old_writer.reset();

  auto reader = library.match(desc);
  ASSERT_TRUE(reader.ok()) << reader.error().message;

  auto created = library.create(desc, Overwrite::Yes);
  ASSERT_TRUE(created.ok()) << created.error().message;
  std::shared_ptr<CacheObject> writer = created.value();
  ASSERT_TRUE(writeString(*writer, "new"));
  const auto conflict = writer->commit("image/png", "");
  ASSERT_FALSE(conflict.ok());
  EXPECT_EQ(conflict.error().code, ErrorCode::Conflict);
  EXPECT_FALSE(writer->path().has_value());

  const auto during = loadEntry(library.database_path(), desc);
  ASSERT_TRUE(during.has_value());
  EXPECT_EQ(during->cache_file, old_path);
  EXPECT_EQ(during->bytes, 3);
  EXPECT_EQ(countRegularFiles(dir.path() / "tmp"), 1u);

  // 旧 reader 仍能读旧版本。
  auto old_stream = reader.value()->open_read();
  ASSERT_TRUE(old_stream.ok());
  std::string old_content;
  ASSERT_TRUE(readAll(*old_stream.value(), old_content));
  EXPECT_EQ(old_content, "old");

  reader = Result<std::shared_ptr<const CacheObject>>::failure(
      media_library::Error::make(ErrorCode::NotFound, "released"));
  old_stream = Result<std::unique_ptr<IByteReader>>::failure(
      media_library::Error::make(ErrorCode::NotFound, "released"));

  ASSERT_TRUE(writer->commit("image/png", "").ok());
  const auto after = loadEntry(library.database_path(), desc);
  ASSERT_TRUE(after.has_value());
  EXPECT_NE(after->cache_file, old_path);
  EXPECT_EQ(after->bytes, 3);
  EXPECT_EQ(readFile(after->cache_file), "new");
  EXPECT_EQ(countRegularFiles(dir.path() / "tmp"), 0u);
}

TEST(CacheObjectTest, CommitRenameFailureIsRetryable) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor desc{"owner:7", "primary"};
  const std::string content_sha = media_library::sha256_hex("abc");
  const fs::path blocker =
      dir.path() / "objects" / content_sha.substr(0, 2);
  writeFile(blocker, "not a directory");

  auto created = library.create(desc, Overwrite::No);
  ASSERT_TRUE(created.ok()) << created.error().message;
  std::shared_ptr<CacheObject> object = created.value();
  ASSERT_TRUE(writeString(*object, "abc"));

  const auto failed = object->commit("image/png", "");
  ASSERT_FALSE(failed.ok());
  EXPECT_EQ(failed.error().code, ErrorCode::Internal);
  EXPECT_FALSE(object->path().has_value());
  EXPECT_EQ(countRegularFiles(dir.path() / "tmp"), 1u);
  EXPECT_EQ(rowCount(library.database_path()), 0);

  fs::remove(blocker);
  ASSERT_TRUE(object->commit("image/png", "").ok());
  ASSERT_TRUE(object->path().has_value());
  EXPECT_TRUE(fs::is_regular_file(*object->path()));
  EXPECT_EQ(countRegularFiles(dir.path() / "tmp"), 0u);
  EXPECT_EQ(rowCount(library.database_path()), 1);
}

TEST(CacheObjectTest, CommitDbFailureIsRetryable) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor desc{"owner:7", "primary"};
  auto created = library.create(desc, Overwrite::No);
  ASSERT_TRUE(created.ok()) << created.error().message;
  std::shared_ptr<CacheObject> object = created.value();
  ASSERT_TRUE(writeString(*object, "abc"));

  {
    auto session = db::openSqliteSession(library.database_path().string());
    session->exec("DROP TABLE cache_files");
    session->exec("DROP TABLE cache_descriptors");
  }

  const auto failed = object->commit("image/png", "");
  ASSERT_FALSE(failed.ok());
  EXPECT_FALSE(object->path().has_value());
  // 内容寻址先查 cache_files 再 rename；表被删后不会发布文件。
  EXPECT_EQ(countRegularFilesRecursive(dir.path() / "objects"), 0u);
  // 临时文件保留，供重建 schema 后重试。
  EXPECT_EQ(countRegularFiles(dir.path() / "tmp"), 1u);

  recreateSchema(library.database_path());
  ASSERT_TRUE(object->commit("image/png", "").ok());
  EXPECT_TRUE(fs::is_regular_file(*object->path()));
  EXPECT_EQ(rowCount(library.database_path()), 1);
  EXPECT_EQ(loadEntry(library.database_path(), desc)->bytes, 3);
}

TEST(CacheTeeTest, OpenHitReturnsReadStreamWithoutCallingFactory) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor desc{"owner:7", "primary"};
  ASSERT_TRUE(commitViaOpen(library, desc, "hit-bytes", "image/png"));

  auto probe = std::make_shared<SourceProbe>();
  auto opened = library.open(
      desc, sourceFactory("unused", "image/png", true, true, -1, probe),
      "image/png");
  ASSERT_TRUE(opened.ok()) << opened.error().message;
  EXPECT_FALSE(probe->factory_called);
  EXPECT_EQ(musicd::io::as_local_path(opened.value().get()), nullptr);
  EXPECT_EQ(musicd::io::as_stream_metadata(opened.value().get())->info().mime_type, "image/png");

  std::string content;
  ASSERT_TRUE(readAll(*opened.value(), content));
  EXPECT_EQ(content, "hit-bytes");
}

TEST(CacheTeeTest, OpenMissTeesAndCommitsOnEof) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor desc{"owner:7", "primary"};
  auto probe = std::make_shared<SourceProbe>();
  auto opened = library.open(desc,
                             sourceFactory("tee-data", "image/jpeg",
                                           true, false, -1, probe),
                             "image/webp");
  ASSERT_TRUE(opened.ok()) << opened.error().message;
  EXPECT_FALSE(probe->factory_called);
  EXPECT_EQ(musicd::io::as_local_path(opened.value().get()), nullptr);

  std::string content;
  ASSERT_TRUE(readAll(*opened.value(), content));
  EXPECT_EQ(content, "tee-data");
  EXPECT_TRUE(probe->factory_called);

  const auto entry = loadEntry(library.database_path(), desc);
  ASSERT_TRUE(entry.has_value());
  EXPECT_EQ(entry->bytes, 8);
  EXPECT_EQ(entry->mime_type, "image/webp");
  EXPECT_EQ(readFile(entry->cache_file), "tee-data");
  EXPECT_EQ(countRegularFiles(dir.path() / "tmp"), 0u);
}

TEST(CacheTeeTest, OpenMissCommitsAtExactContentLength) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor desc{"owner:7", "primary"};
  auto opened = library.open(desc,
                             sourceFactory("0123456789", "image/png",
                                           true, true),
                             "image/png");
  ASSERT_TRUE(opened.ok()) << opened.error().message;
  std::vector<std::byte> buffer(10);

  auto first = opened.value()->read(ByteSpan(buffer.data(), buffer.size()));
  ASSERT_TRUE(first.ok());
  EXPECT_EQ(first.value(), 10u);
  // 已读满 content_length，没有等到下一次 EOF 就应该 commit。
  EXPECT_TRUE(loadEntry(library.database_path(), desc).has_value());

  auto second = opened.value()->read(ByteSpan(buffer.data(), buffer.size()));
  ASSERT_TRUE(second.ok());
  EXPECT_EQ(second.value(), 0u);
}

TEST(CacheTeeTest, CancelDoesNotCommitAndCancelsSource) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor desc{"owner:7", "primary"};
  auto probe = std::make_shared<SourceProbe>();
  auto opened = library.open(desc,
                             sourceFactory(std::string(100, 'x'), "image/png",
                                           true, true, -1, probe),
                             "image/png");
  ASSERT_TRUE(opened.ok()) << opened.error().message;
  std::vector<std::byte> buffer(8);
  auto first = opened.value()->read(ByteSpan(buffer.data(), buffer.size()));
  ASSERT_TRUE(first.ok());
  EXPECT_EQ(first.value(), 8u);

  opened.value()->abort();
  EXPECT_TRUE(probe->cancelled);
  EXPECT_EQ(rowCount(library.database_path()), 0);
  EXPECT_EQ(countRegularFiles(dir.path() / "tmp"), 0u);

  auto after = opened.value()->read(ByteSpan(buffer.data(), buffer.size()));
  ASSERT_FALSE(after.ok());
  EXPECT_EQ(after.error(), ByteIoError::Aborted);
}

TEST(CacheTeeTest, PartialReadThenDestroyDoesNotCommit) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor desc{"owner:7", "primary"};
  {
    auto opened = library.open(desc,
                               sourceFactory(std::string(100, 'x'),
                                             "image/png", true, true),
                               "image/png");
    ASSERT_TRUE(opened.ok()) << opened.error().message;
    std::vector<std::byte> buffer(8);
    auto first = opened.value()->read(ByteSpan(buffer.data(), buffer.size()));
    ASSERT_TRUE(first.ok());
    EXPECT_EQ(first.value(), 8u);
    EXPECT_EQ(countRegularFiles(dir.path() / "tmp"), 1u);
  }
  EXPECT_EQ(rowCount(library.database_path()), 0);
  EXPECT_EQ(countRegularFiles(dir.path() / "tmp"), 0u);
}

TEST(CacheTeeTest, SeekZeroBeforeReadIsAllowedAndStillCommits) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor desc{"owner:7", "primary"};
  auto opened = library.open(desc, sourceFactory("seekable"),
                             "image/png");
  ASSERT_TRUE(opened.ok()) << opened.error().message;
  ASSERT_TRUE(seekTo(*opened.value(), 0).ok());

  std::string content;
  ASSERT_TRUE(readAll(*opened.value(), content));
  EXPECT_EQ(content, "seekable");
  EXPECT_TRUE(loadEntry(library.database_path(), desc).has_value());
}

TEST(CacheTeeTest, NonZeroSeekBypassesCache) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor desc{"owner:7", "primary"};
  auto opened = library.open(desc, sourceFactory("abcdef"),
                             "image/png");
  ASSERT_TRUE(opened.ok()) << opened.error().message;
  ASSERT_TRUE(seekTo(*opened.value(), 2).ok());

  std::string content;
  ASSERT_TRUE(readAll(*opened.value(), content));
  EXPECT_EQ(content, "cdef");
  EXPECT_EQ(rowCount(library.database_path()), 0);
  EXPECT_EQ(countRegularFiles(dir.path() / "tmp"), 0u);
}

TEST(CacheTeeTest, SeekAfterReadBypassesCache) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor desc{"owner:7", "primary"};
  auto opened = library.open(desc, sourceFactory("abcdef"),
                             "image/png");
  ASSERT_TRUE(opened.ok()) << opened.error().message;
  std::vector<std::byte> buffer(2);
  auto first = opened.value()->read(ByteSpan(buffer.data(), buffer.size()));
  ASSERT_TRUE(first.ok());
  EXPECT_EQ(std::string(reinterpret_cast<const char *>(buffer.data()),
                        first.value()),
            "ab");

  ASSERT_TRUE(seekTo(*opened.value(), 0).ok());
  std::string content;
  ASSERT_TRUE(readAll(*opened.value(), content));
  EXPECT_EQ(content, "abcdef");
  EXPECT_EQ(rowCount(library.database_path()), 0);
  EXPECT_EQ(countRegularFiles(dir.path() / "tmp"), 0u);
}

TEST(CacheTeeTest, SourceErrorAbortsCacheAndReturnsError) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor desc{"owner:7", "primary"};
  auto opened = library.open(desc,
                             sourceFactory(std::string(100, 'x'),
                                           "image/png", true, true, 4),
                             "image/png");
  ASSERT_TRUE(opened.ok()) << opened.error().message;
  std::vector<std::byte> buffer(4);
  auto first = opened.value()->read(ByteSpan(buffer.data(), buffer.size()));
  ASSERT_TRUE(first.ok());
  EXPECT_EQ(first.value(), 4u);

  auto second = opened.value()->read(ByteSpan(buffer.data(), buffer.size()));
  ASSERT_FALSE(second.ok());
  EXPECT_EQ(second.error(), ByteIoError::Io);
  EXPECT_EQ(rowCount(library.database_path()), 0);
  EXPECT_EQ(countRegularFiles(dir.path() / "tmp"), 0u);
}

TEST(CacheTeeTest, CacheWriteFailureDoesNotBreakClientStream) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  // 把 tmp 目录替换成普通文件，让缓存写临时文件失败。
  std::error_code ec;
  fs::remove_all(dir.path() / "tmp", ec);
  writeFile(dir.path() / "tmp", "not a directory");

  const ImageCacheDescriptor desc{"owner:7", "primary"};
  auto opened = library.open(desc, sourceFactory("still-flows"),
                             "image/png");
  ASSERT_TRUE(opened.ok()) << opened.error().message;

  std::string content;
  ASSERT_TRUE(readAll(*opened.value(), content));
  EXPECT_EQ(content, "still-flows");
  EXPECT_EQ(rowCount(library.database_path()), 0);
}

TEST(CacheTeeTest, MimeRoundTripsThroughCache) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor desc{"owner:7", "primary"};
  ASSERT_TRUE(commitViaOpen(library, desc, "mime-bytes", "image/webp"));

  auto matched = library.match(desc);
  ASSERT_TRUE(matched.ok()) << matched.error().message;
  EXPECT_EQ(matched.value()->mime_type(), "image/webp");
  auto read = matched.value()->open_read();
  ASSERT_TRUE(read.ok());
  EXPECT_EQ(musicd::io::as_stream_metadata(read.value().get())->info().mime_type, "image/webp");
}

TEST(CacheTeeTest, ExistingEntryHitDoesNotConsultSource) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor desc{"owner:7", "primary"};
  ASSERT_TRUE(commitViaOpen(library, desc, "old", "image/png"));

  auto probe = std::make_shared<SourceProbe>();
  auto opened = library.open(desc,
                             sourceFactory("new", "image/png", true, true, -1,
                                           probe),
                             "image/png");
  ASSERT_TRUE(opened.ok()) << opened.error().message;
  EXPECT_FALSE(probe->factory_called);
  EXPECT_EQ(musicd::io::as_local_path(opened.value().get()), nullptr);

  std::string content;
  ASSERT_TRUE(readAll(*opened.value(), content));
  EXPECT_EQ(content, "old");
  EXPECT_FALSE(probe->factory_called);

  const auto entry = loadEntry(library.database_path(), desc);
  ASSERT_TRUE(entry.has_value());
  EXPECT_EQ(entry->bytes, 3);
  EXPECT_EQ(readFile(entry->cache_file), "old");
  EXPECT_EQ(rowCount(library.database_path()), 1);
  EXPECT_EQ(countRegularFiles(dir.path() / "tmp"), 0u);
}

TEST(CacheRefcountTest, GcSkipsLiveReaderAndEvictsAfterRelease) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();
  options.max_bytes = 1;

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor desc{"owner:7", "primary"};
  auto writer = commitViaWriter(library, desc, "123456", "image/png");
  ASSERT_NE(writer, nullptr);
  const std::string path = *writer->path();
  writer.reset();

  auto reader = library.match(desc);
  ASSERT_TRUE(reader.ok()) << reader.error().message;
  EXPECT_EQ(rowCount(library.database_path()), 1);

  library.gc();
  EXPECT_EQ(rowCount(library.database_path()), 1);
  EXPECT_TRUE(fs::exists(path));

  reader = Result<std::shared_ptr<const CacheObject>>::failure(
      media_library::Error::make(ErrorCode::NotFound, "released"));
  library.gc();
  EXPECT_EQ(rowCount(library.database_path()), 0);
  EXPECT_FALSE(fs::exists(path));
}

TEST(CacheRefcountTest, PathOnlyDoesNotProtectFromGc) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();
  options.max_bytes = 1;

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor desc{"owner:7", "primary"};
  auto writer = commitViaWriter(library, desc, "123456", "image/png");
  ASSERT_NE(writer, nullptr);
  const std::string path = *writer->path();
  writer.reset();

  {
    auto reader = library.match(desc);
    ASSERT_TRUE(reader.ok()) << reader.error().message;
    EXPECT_EQ(*reader.value()->path(), path);
  }

  library.gc();
  EXPECT_EQ(rowCount(library.database_path()), 0);
  EXPECT_FALSE(fs::exists(path));
}

TEST(CacheLibraryTest, MatchReturnsCommittedEntryAndServesBytes) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  const ImageCacheDescriptor desc{"owner:7:artwork:9", "front"};
  const fs::path cache_file = dir.path() / "entry.bin";
  writeFile(cache_file, "cached-bytes");

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const std::int64_t created = 100;
  insertEntry(library.database_path(), desc, cache_file.string(), 12,
              "image/png", created, 1);

  auto hit = library.match(desc);
  ASSERT_TRUE(hit.ok()) << hit.error().message;
  std::shared_ptr<const CacheObject> object = hit.value();
  ASSERT_NE(object, nullptr);
  EXPECT_EQ(object->key(), media_library::image_cache_key(desc));
  EXPECT_EQ(object->type(), "image");
  EXPECT_EQ(object->size(), 12);
  EXPECT_EQ(object->mime_type(), "image/png");
  ASSERT_TRUE(object->path().has_value());
  EXPECT_EQ(*object->path(), cache_file.string());

  auto stream = object->open_read();
  ASSERT_TRUE(stream.ok()) << stream.error().message;
  EXPECT_EQ(musicd::io::as_local_path(stream.value().get()), nullptr);
  std::string content;
  ASSERT_TRUE(readAll(*stream.value(), content));
  EXPECT_EQ(content, "cached-bytes");

  const auto stats = library.stats();
  EXPECT_EQ(stats.entries, 1u);
  EXPECT_EQ(stats.bytes, 12u);

  auto session = db::openSqliteSession(library.database_path().string());
  const auto row = session->query(
      "SELECT f.last_hit_at FROM cache_descriptors d JOIN cache_files f "
      "ON f.content_sha256 = d.content_sha256 WHERE d.key=?",
      {media_library::image_cache_key(desc)});
  ASSERT_EQ(row.rows.size(), 1u);
  EXPECT_GT(std::get<std::int64_t>(row.rows.front().at(0).value), created);
}

TEST(CacheLibraryTest, MatchMissReturnsNotFound) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  auto miss = library.match({"owner:7", "primary"});
  ASSERT_FALSE(miss.ok());
  EXPECT_EQ(miss.error().code, ErrorCode::NotFound);
}

TEST(CacheLibraryTest, MatchDropsRowWhenFileIsMissing) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  const ImageCacheDescriptor desc{"owner:7", "primary"};

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  insertEntry(library.database_path(), desc,
              (dir.path() / "missing.bin").string(), 10, "image/png", 1, 1);

  auto miss = library.match(desc);
  ASSERT_FALSE(miss.ok());
  EXPECT_EQ(miss.error().code, ErrorCode::NotFound);

  auto session = db::openSqliteSession(library.database_path().string());
  const auto count = session->query("SELECT COUNT(*) FROM cache_descriptors");
  ASSERT_EQ(count.rows.size(), 1u);
  EXPECT_EQ(std::get<std::int64_t>(count.rows.front().at(0).value), 0);
  EXPECT_EQ(rowCount(library.database_path()), 0);
}

TEST(CacheLibraryTest, CreateConflictsOnExistingEntryThenOverwrites) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  const ImageCacheDescriptor desc{"owner:7", "primary"};
  const fs::path old_file = dir.path() / "entry.bin";
  writeFile(old_file, "old");

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  insertEntry(library.database_path(), desc, old_file.string(), 3,
              "image/png", 1, 1);

  auto conflict = library.create(desc, Overwrite::No);
  ASSERT_FALSE(conflict.ok());
  EXPECT_EQ(conflict.error().code, ErrorCode::Conflict);

  auto created = library.create(desc, Overwrite::Yes);
  ASSERT_TRUE(created.ok()) << created.error().message;
  std::shared_ptr<CacheObject> writer = created.value();
  ASSERT_TRUE(writeString(*writer, "new"));
  ASSERT_TRUE(writer->commit("image/jpeg", "").ok());

  const auto entry = loadEntry(library.database_path(), desc);
  ASSERT_TRUE(entry.has_value());
  EXPECT_NE(entry->cache_file, old_file.string());
  EXPECT_EQ(entry->bytes, 3);
  EXPECT_EQ(entry->mime_type, "image/jpeg");

  auto hit = library.match(desc);
  ASSERT_TRUE(hit.ok()) << hit.error().message;
  auto stream = hit.value()->open_read();
  ASSERT_TRUE(stream.ok());
  std::string content;
  ASSERT_TRUE(readAll(*stream.value(), content));
  EXPECT_EQ(content, "new");
}

TEST(CacheLibraryTest, CreateWithoutOverwriteStartsPendingWriter) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor desc{"owner:8", "primary"};
  auto created = library.create(desc, Overwrite::No);
  ASSERT_TRUE(created.ok()) << created.error().message;
  std::shared_ptr<CacheObject> object = created.value();
  ASSERT_NE(object, nullptr);
  EXPECT_EQ(object->key(), media_library::image_cache_key(desc));
  EXPECT_EQ(object->type(), "image");

  auto miss = library.match(desc);
  ASSERT_FALSE(miss.ok());
  EXPECT_EQ(miss.error().code, ErrorCode::NotFound);
}

TEST(CacheLibraryTest, CreateReplacesDanglingRowWithoutOverwrite) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  const ImageCacheDescriptor desc{"owner:9", "primary"};

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  insertEntry(library.database_path(), desc,
              (dir.path() / "gone.bin").string(), 5, "image/png", 1, 1);

  auto created = library.create(desc, Overwrite::No);
  ASSERT_TRUE(created.ok()) << created.error().message;

  // create 只清掉悬空的 descriptor 行；文件行没有 descriptor 指向它，
  // 由零引用 GC 处理。
  auto session = db::openSqliteSession(library.database_path().string());
  const auto count = session->query("SELECT COUNT(*) FROM cache_descriptors");
  ASSERT_EQ(count.rows.size(), 1u);
  EXPECT_EQ(std::get<std::int64_t>(count.rows.front().at(0).value), 0);
  EXPECT_EQ(rowCount(library.database_path()), 1);

  library.gc();
  EXPECT_EQ(rowCount(library.database_path()), 0);
}

TEST(CacheLibraryTest, MatchIsSafeFromMultipleThreads) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  const ImageCacheDescriptor desc{"owner:7", "primary"};
  const fs::path cache_file = dir.path() / "entry.bin";
  writeFile(cache_file, "threaded");

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  insertEntry(library.database_path(), desc, cache_file.string(), 8,
              "image/png", 1, 1);

  std::atomic<int> failures{0};
  std::vector<std::thread> threads;
  for (int i = 0; i < 4; ++i) {
    threads.emplace_back([&library, &desc, &failures]() {
      for (int attempt = 0; attempt < 5; ++attempt) {
        auto hit = library.match(desc);
        if (!hit.ok()) {
          failures.fetch_add(1);
        }
      }
    });
  }
  for (std::thread &thread : threads) {
    thread.join();
  }
  EXPECT_EQ(failures.load(), 0);
}

TEST(CacheDedupTest, SameContentAcrossDescriptorsStoresOneFile) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor a{"owner:1:artwork:1", "front"};
  const ImageCacheDescriptor b{"owner:2:artwork:2", "front"};
  auto first = commitViaWriter(library, a, "shared-bytes", "image/jpeg");
  auto second = commitViaWriter(library, b, "shared-bytes", "image/webp");
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);

  // 内容相同：只有一个文件行、一个磁盘文件，两个 descriptor 指向它。
  EXPECT_EQ(rowCount(library.database_path()), 1);
  EXPECT_EQ(descriptorCount(library.database_path()), 2);
  EXPECT_EQ(countRegularFilesRecursive(dir.path() / "objects"), 1u);
  const auto entry_a = loadEntry(library.database_path(), a);
  const auto entry_b = loadEntry(library.database_path(), b);
  ASSERT_TRUE(entry_a.has_value());
  ASSERT_TRUE(entry_b.has_value());
  EXPECT_EQ(entry_a->cache_file, entry_b->cache_file);
  EXPECT_EQ(entry_a->content_sha256, entry_b->content_sha256);
  EXPECT_EQ(entry_a->content_sha256,
            media_library::sha256_hex("shared-bytes"));
  // mime 是 descriptor 自己的属性，不因共享文件被覆盖。
  EXPECT_EQ(entry_a->mime_type, "image/jpeg");
  EXPECT_EQ(entry_b->mime_type, "image/webp");

  // 两个 descriptor 都能读到同一份字节。
  for (const ImageCacheDescriptor &desc : {a, b}) {
    auto hit = library.match(desc);
    ASSERT_TRUE(hit.ok()) << hit.error().message;
    auto stream = hit.value()->open_read();
    ASSERT_TRUE(stream.ok()) << stream.error().message;
    std::string content;
    ASSERT_TRUE(readAll(*stream.value(), content));
    EXPECT_EQ(content, "shared-bytes");
  }
}

TEST(CacheDedupTest, SameDescriptorSameContentReusesFile) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor desc{"owner:3", "primary"};
  auto first = commitViaWriter(library, desc, "repeat", "image/png");
  ASSERT_NE(first, nullptr);
  const std::string first_path = *first->path();
  first.reset();

  auto second = commitViaWriter(library, desc, "repeat", "image/png");
  ASSERT_NE(second, nullptr);
  EXPECT_EQ(*second->path(), first_path);
  EXPECT_EQ(rowCount(library.database_path()), 1);
  EXPECT_EQ(descriptorCount(library.database_path()), 1);
  EXPECT_EQ(countRegularFilesRecursive(dir.path() / "objects"), 1u);
  EXPECT_EQ(countRegularFiles(dir.path() / "tmp"), 0u);
}

TEST(CacheDedupTest, SameDescriptorNewContentLeavesOldFileForZeroRefGc) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor desc{"owner:4", "primary"};
  auto first = commitViaWriter(library, desc, "old-bytes", "image/png");
  ASSERT_NE(first, nullptr);
  const std::string old_path = *first->path();
  first.reset();

  auto second = commitViaWriter(library, desc, "new-bytes", "image/png");
  ASSERT_NE(second, nullptr);
  const std::string new_path = *second->path();
  second.reset();
  EXPECT_NE(old_path, new_path);

  // descriptor 已指向新文件；旧文件没有 descriptor 指向，GC 后清掉。
  EXPECT_EQ(descriptorCount(library.database_path()), 1);
  EXPECT_EQ(rowCount(library.database_path()), 2);
  EXPECT_TRUE(fs::exists(old_path));
  library.gc();
  EXPECT_EQ(rowCount(library.database_path()), 1);
  EXPECT_FALSE(fs::exists(old_path));
  EXPECT_TRUE(fs::exists(new_path));
}

TEST(CacheDedupTest, GcRemovesAllDescriptorsPointingAtEvictedFile) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();
  options.max_bytes = 1;

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor a{"owner:5:artwork:1", "front"};
  const ImageCacheDescriptor b{"owner:6:artwork:2", "back"};
  auto first = commitViaWriter(library, a, "shared", "image/png");
  auto second = commitViaWriter(library, b, "shared", "image/png");
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);
  const std::string path = *first->path();
  first.reset();
  second.reset();
  EXPECT_EQ(descriptorCount(library.database_path()), 2);

  library.gc();
  EXPECT_EQ(rowCount(library.database_path()), 0);
  EXPECT_EQ(descriptorCount(library.database_path()), 0);
  EXPECT_FALSE(fs::exists(path));
}

TEST(CacheDedupTest, SharedFileStaysWhileAnyDescriptorReaderLives) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();
  options.max_bytes = 1;

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor a{"owner:7:artwork:1", "front"};
  const ImageCacheDescriptor b{"owner:8:artwork:2", "front"};
  auto first = commitViaWriter(library, a, "shared-ref", "image/png");
  auto second = commitViaWriter(library, b, "shared-ref", "image/png");
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);
  const std::string path = *first->path();
  first.reset();
  second.reset();

  auto reader_a = library.match(a);
  ASSERT_TRUE(reader_a.ok()) << reader_a.error().message;
  auto reader_b = library.match(b);
  ASSERT_TRUE(reader_b.ok()) << reader_b.error().message;

  // 两个 reader 指向同一个文件：释放一个仍不足以清理。
  reader_a = Result<std::shared_ptr<const CacheObject>>::failure(
      media_library::Error::make(ErrorCode::NotFound, "released"));
  library.gc();
  EXPECT_EQ(rowCount(library.database_path()), 1);
  EXPECT_EQ(descriptorCount(library.database_path()), 2);
  EXPECT_TRUE(fs::exists(path));

  reader_b = Result<std::shared_ptr<const CacheObject>>::failure(
      media_library::Error::make(ErrorCode::NotFound, "released"));
  library.gc();
  EXPECT_EQ(rowCount(library.database_path()), 0);
  EXPECT_EQ(descriptorCount(library.database_path()), 0);
  EXPECT_FALSE(fs::exists(path));
}

TEST(CacheDedupTest, GcRemovesFileWithoutDescriptorsEvenWithoutTtl) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const fs::path orphan = dir.path() / "objects" / "aa" / "orphan.bin";
  fs::create_directories(orphan.parent_path());
  writeFile(orphan, "orphan");
  insertFileRow(library.database_path(), media_library::sha256_hex("orphan"),
                orphan.string(), 6, 1, 1);
  EXPECT_EQ(rowCount(library.database_path()), 1);

  library.gc();
  EXPECT_EQ(rowCount(library.database_path()), 0);
  EXPECT_FALSE(fs::exists(orphan));
}

TEST(CacheDedupTest, MatchDropsFileRowAndAllDescriptorsWhenFileMissing) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor a{"owner:9:artwork:1", "front"};
  const ImageCacheDescriptor b{"owner:9:artwork:2", "back"};
  const std::string content_sha = media_library::sha256_hex("gone");
  insertFileRow(library.database_path(), content_sha,
                (dir.path() / "gone.bin").string(), 4, 1, 1);
  insertDescriptorRow(library.database_path(), a, "image/png", content_sha, 1);
  insertDescriptorRow(library.database_path(), b, "image/png", content_sha, 1);

  auto miss = library.match(a);
  ASSERT_FALSE(miss.ok());
  EXPECT_EQ(miss.error().code, ErrorCode::NotFound);
  EXPECT_EQ(rowCount(library.database_path()), 0);
  EXPECT_EQ(descriptorCount(library.database_path()), 0);
}

TEST(CacheDedupTest, StatsCountsFilesNotDescriptors) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor a{"owner:10:artwork:1", "front"};
  const ImageCacheDescriptor b{"owner:10:artwork:2", "back"};
  auto first = commitViaWriter(library, a, "same-stats", "image/png");
  auto second = commitViaWriter(library, b, "same-stats", "image/png");
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);

  const media_library::Stats stats = library.stats();
  EXPECT_EQ(stats.entries, 1u);
  EXPECT_EQ(stats.bytes, 10u);
}

TEST(CacheLibraryRevalidationTest, ChangedEtagInvalidatesEntryAndServesOldBytes) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor desc{"owner:9", "primary"};
  auto created = library.create(desc, Overwrite::No);
  ASSERT_TRUE(created.ok()) << created.error().message;
  std::shared_ptr<CacheObject> object = created.value();
  ASSERT_TRUE(writeString(*object, "old"));
  ASSERT_TRUE(object->commit("image/png", "etag:v1").ok());

  // 让条目变成 stale：再验证只在超过 7 天时入队。
  {
    auto session = db::openSqliteSession(library.database_path().string());
    session->exec("UPDATE cache_descriptors SET validated_at=0");
  }

  int calls = 0;
  auto validator = [&calls] {
    ++calls;
    media_library::CacheValidation result;
    result.ok = true;
    result.etag = "etag:v2";
    return result;
  };

  auto matched = library.match(desc, validator);
  ASSERT_TRUE(matched.ok()) << matched.error().message;
  EXPECT_EQ(matched.value()->etag(), "etag:v1");

  // 后台线程比对上游 etag 后应把条目标记为失效。
  bool invalid = false;
  for (int attempt = 0; attempt < 100 && !invalid; ++attempt) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    auto session = db::openSqliteSession(library.database_path().string());
    const auto rows = session->query(
        "SELECT invalid FROM cache_descriptors WHERE key=?",
        {media_library::image_cache_key(desc)});
    invalid = !rows.rows.empty() &&
              std::get<std::int64_t>(rows.rows.front().at(0).value) != 0;
  }
  EXPECT_TRUE(invalid);

  // 失效条目回源失败时必须回落旧字节，而不是 5xx。
  auto opened = library.open(
      desc,
      []() -> media_library::Result<std::unique_ptr<IByteReader>> {
        return media_library::Result<std::unique_ptr<IByteReader>>::failure(
            media_library::Error::make(media_library::ErrorCode::ProviderUnavailable,
                                       "upstream down"));
      },
      "image/png");
  ASSERT_TRUE(opened.ok()) << opened.error().message;
  std::string content;
  ASSERT_TRUE(readAll(*opened.value(), content));
  EXPECT_EQ(content, "old");
}

TEST(CacheLibraryRevalidationTest, ZeroWorkersNeverEnqueuesValidator) {
  const TempCacheDir dir;
  CacheLibraryOptions options;
  options.directory = dir.path();
  options.revalidate_workers = 0;

  CacheLibrary library(options);
  std::string error;
  ASSERT_TRUE(library.init(error)) << error;

  const ImageCacheDescriptor desc{"owner:11", "primary"};
  auto created = library.create(desc, Overwrite::No);
  ASSERT_TRUE(created.ok()) << created.error().message;
  std::shared_ptr<CacheObject> object = created.value();
  ASSERT_TRUE(writeString(*object, "old"));
  ASSERT_TRUE(object->commit("image/png", "etag:v1").ok());

  // 让条目 stale：正常情况下会触发再验证入队。
  {
    auto session = db::openSqliteSession(library.database_path().string());
    session->exec("UPDATE cache_descriptors SET validated_at=0");
  }

  std::atomic<int> calls{0};
  auto validator = [&calls] {
    calls.fetch_add(1);
    media_library::CacheValidation result;
    result.ok = true;
    result.etag = "etag:v2";
    return result;
  };

  auto matched = library.match(desc, validator);
  ASSERT_TRUE(matched.ok()) << matched.error().message;
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  EXPECT_EQ(calls.load(), 0);
}
