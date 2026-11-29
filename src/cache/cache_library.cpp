#include "cache/cache_library.h"

#include "db.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace media_library {
namespace {

namespace fs = std::filesystem;

using Clock = std::chrono::system_clock;

std::int64_t nowSeconds() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             Clock::now().time_since_epoch())
      .count();
}

std::string randomHex(std::size_t bytes) {
  static thread_local std::mt19937_64 rng{std::random_device{}()};
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(bytes * 2);
  for (std::size_t i = 0; i < bytes; ++i) {
    const unsigned char value = static_cast<unsigned char>(rng() & 0xff);
    out.push_back(kHex[value >> 4]);
    out.push_back(kHex[value & 0x0f]);
  }
  return out;
}

// 每个线程各持一条 SQLite 连接，绝不跨线程共享 Session。
// 与旧 image_cache 的 openDb 保持一致：同一线程内按路径复用。
db::Session &openDb(const fs::path &path) {
  static thread_local std::unordered_map<std::string,
                                        std::unique_ptr<db::Session>>
      connections;
  const std::string key = path.string();
  const auto it = connections.find(key);
  if (it != connections.end()) {
    return *it->second;
  }
  auto session = db::openSqliteSession(key);
  db::Session &result = *session;
  connections.emplace(key, std::move(session));
  return result;
}

Error cacheError(ErrorCode code, std::string message) {
  return Error::make(code, std::move(message));
}

std::int64_t intAt(const db::Row &row, std::size_t index) {
  return std::get<std::int64_t>(row.at(index).value);
}

std::string textAt(const db::Row &row, std::size_t index) {
  return std::get<std::string>(row.at(index).value);
}

fs::path resolvePath(const fs::path &directory, const std::string &stored) {
  fs::path path(stored);
  if (path.is_relative() && !directory.empty()) {
    path = directory / path;
  }
  return path;
}

std::string canonicalString(const fs::path &path) {
  std::error_code ec;
  const fs::path canonical = fs::weakly_canonical(path, ec);
  return ec ? path.lexically_normal().string() : canonical.string();
}

bool isUnderDirectory(const fs::path &directory, const fs::path &path) {
  if (directory.empty()) {
    return false;
  }
  std::error_code ec;
  const fs::path base = fs::weakly_canonical(directory, ec);
  if (ec) {
    return false;
  }
  const fs::path target = fs::weakly_canonical(path, ec);
  if (ec) {
    return false;
  }
  const fs::path relative = target.lexically_relative(base);
  if (relative.empty()) {
    return false;
  }
  for (const fs::path &part : relative) {
    if (part == "..") {
      return false;
    }
  }
  return true;
}

void removeOwnedFile(const fs::path &directory, const std::string &stored) {
  const fs::path path = resolvePath(directory, stored);
  if (!isUnderDirectory(directory, path)) {
    return;
  }
  std::error_code ec;
  fs::remove(path, ec);
}

struct CacheRow {
  std::string key;
  std::string type;
  std::string cache_file;
  std::string mime_type;
  std::string cache_tag;
  std::int64_t bytes = 0;
  std::int64_t created_at = 0;
  std::int64_t last_hit_at = 0;
};

std::optional<CacheRow> lookupRow(db::Session &database, const std::string &key,
                                  const std::string &type) {
  const db::ResultSet result = database.query(
      "SELECT key, type, cache_file, bytes, mime_type, cache_tag, "
      "created_at, last_hit_at FROM cache_entries WHERE key=? AND type=?",
      {key, type});
  if (result.rows.empty()) {
    return std::nullopt;
  }
  const db::Row &row = result.rows.front();
  CacheRow entry;
  entry.key = textAt(row, 0);
  entry.type = textAt(row, 1);
  entry.cache_file = textAt(row, 2);
  entry.bytes = intAt(row, 3);
  entry.mime_type = textAt(row, 4);
  entry.cache_tag = textAt(row, 5);
  entry.created_at = intAt(row, 6);
  entry.last_hit_at = intAt(row, 7);
  return entry;
}

void ensureSchema(db::Session &database) {
  database.exec("CREATE TABLE IF NOT EXISTS cache_entries ("
                "key TEXT PRIMARY KEY,"
                "type TEXT NOT NULL,"
                "cache_file TEXT NOT NULL,"
                "bytes INTEGER NOT NULL,"
                "mime_type TEXT NOT NULL DEFAULT '',"
                "cache_tag TEXT NOT NULL DEFAULT '',"
                "created_at INTEGER NOT NULL,"
                "last_hit_at INTEGER NOT NULL)");
  // GC 两条路径：按类型 + 最近命中淘汰；按类型扫描字节数做容量统计。
  database.exec("CREATE INDEX IF NOT EXISTS idx_cache_entries_type_hit "
                "ON cache_entries(type, last_hit_at)");
  database.exec("CREATE INDEX IF NOT EXISTS idx_cache_entries_type_bytes "
                "ON cache_entries(type, bytes)");
  const db::ResultSet version = database.query("PRAGMA user_version");
  const int value =
      version.rows.empty() ? 0 : static_cast<int>(intAt(version.rows.front(), 0));
  if (value == 0) {
    database.exec("PRAGMA user_version=1");
  }
}

// 已发布条目的共享状态。所有句柄（CacheObject / 读流）持有它；
// 库内注册表只保留 weak_ptr，因此 use_count() > 1 即代表还有 live reader。
struct CacheEntryState {
  std::string key;
  std::string type;
  std::string cache_file;
  std::string mime_type;
  std::string cache_tag;
  std::int64_t bytes = 0;
};

bool sameEntry(const std::shared_ptr<const CacheEntryState> &state,
               const CacheEntryState &other) {
  return state->key == other.key && state->cache_file == other.cache_file &&
         state->bytes == other.bytes && state->mime_type == other.mime_type &&
         state->cache_tag == other.cache_tag;
}

class CacheReadStream final : public ByteStream {
public:
  CacheReadStream(std::shared_ptr<const CacheEntryState> state,
                  std::unique_ptr<ByteStream> inner)
      : state_(std::move(state)), inner_(std::move(inner)) {}

  StreamInfo info() const override { return inner_->info(); }
  Status prepare() override { return inner_->prepare(); }
  Result<std::vector<std::byte>> read(std::size_t max_bytes) override {
    return inner_->read(max_bytes);
  }
  Status seek(std::int64_t offset) override { return inner_->seek(offset); }
  void cancel() override { inner_->cancel(); }

  // 缓存读流永远不走 Drogon 的零拷贝文件路径：否则 HTTP 层会绕过
  // CacheReadStream，引用计数也不再保护文件。
  std::optional<std::string> local_path() const override {
    return std::nullopt;
  }

private:
  std::shared_ptr<const CacheEntryState> state_;
  std::unique_ptr<ByteStream> inner_;
};

Result<std::unique_ptr<ByteStream>>
makeCacheReadStream(std::shared_ptr<const CacheEntryState> state) {
  auto opened = make_file_stream(state->cache_file, state->mime_type);
  if (!opened.ok()) {
    return Result<std::unique_ptr<ByteStream>>::failure(opened.error());
  }
  std::unique_ptr<ByteStream> stream(
      new CacheReadStream(std::move(state), std::move(opened).value()));
  return Result<std::unique_ptr<ByteStream>>::success(std::move(stream));
}

class StoredCacheObject final : public CacheObject {
public:
  explicit StoredCacheObject(std::shared_ptr<const CacheEntryState> state)
      : state_(std::move(state)) {}

  std::string key() const override { return state_->key; }
  std::string type() const override { return state_->type; }
  std::int64_t size() const override { return state_->bytes; }
  std::string mime_type() const override { return state_->mime_type; }
  std::string cache_tag() const override { return state_->cache_tag; }

  Status write(const std::byte *, std::size_t) override {
    return Status::failure(
        cacheError(ErrorCode::Unsupported, "cache entry is read-only"));
  }

  // 已提交对象的 commit 是幂等 no-op。
  Status commit(std::string) override { return Status::success(); }

  void abort() override {}

  Result<std::unique_ptr<ByteStream>> open_read() const override {
    return makeCacheReadStream(state_);
  }

  std::optional<std::string> path() const override {
    return state_->cache_file;
  }

private:
  std::shared_ptr<const CacheEntryState> state_;
};

} // namespace

struct CacheLibrary::Core {
  explicit Core(CacheLibraryOptions opts) : options(std::move(opts)) {}

  bool hasLiveReader(const std::string &key) {
    std::shared_ptr<const CacheEntryState> live;
    {
      std::lock_guard<std::mutex> lock(registry_mu);
      const auto it = by_key.find(key);
      if (it == by_key.end()) {
        return false;
      }
      live = it->second.lock();
      if (!live) {
        by_key.erase(it);
        return false;
      }
    }
    // 本函数自己持有一份；>1 说明还有别的句柄。
    return live.use_count() > 1;
  }

  std::shared_ptr<const CacheEntryState>
  acquireState(const CacheRow &row, const fs::path &path) {
    const CacheEntryState candidate{row.key,          row.type,
                                    path.string(),    row.mime_type,
                                    row.cache_tag,    row.bytes};
    std::lock_guard<std::mutex> lock(registry_mu);
    const auto it = by_key.find(row.key);
    if (it != by_key.end()) {
      const auto live = it->second.lock();
      if (live && sameEntry(live, candidate)) {
        by_file[live->cache_file] = live;
        return live;
      }
    }
    const auto state =
        std::make_shared<const CacheEntryState>(candidate);
    by_key[row.key] = state;
    by_file[state->cache_file] = state;
    return state;
  }

  // 返回真正被注册的状态：如果并发 match 已经为同一版本创建了状态，
  // commit 复用它，避免同一版本出现两个独立 refcount。
  std::shared_ptr<const CacheEntryState>
  publishState(const std::shared_ptr<const CacheEntryState> &candidate) {
    std::lock_guard<std::mutex> lock(registry_mu);
    pending_files.erase(candidate->cache_file);
    const auto it = by_key.find(candidate->key);
    if (it != by_key.end()) {
      const auto live = it->second.lock();
      if (live && sameEntry(live, *candidate)) {
        by_file[live->cache_file] = live;
        return live;
      }
    }
    by_key[candidate->key] = candidate;
    by_file[candidate->cache_file] = candidate;
    return candidate;
  }

  void markPending(const std::string &path) {
    std::lock_guard<std::mutex> lock(registry_mu);
    pending_files.insert(path);
  }

  void clearPending(const std::string &path) {
    std::lock_guard<std::mutex> lock(registry_mu);
    pending_files.erase(path);
  }

  std::set<std::string> liveFiles() {
    std::set<std::string> files;
    std::lock_guard<std::mutex> lock(registry_mu);
    for (auto it = by_file.begin(); it != by_file.end();) {
      const auto live = it->second.lock();
      if (!live) {
        it = by_file.erase(it);
        continue;
      }
      files.insert(canonicalString(it->first));
      ++it;
    }
    files.insert(pending_files.begin(), pending_files.end());
    return files;
  }

  CacheLibraryOptions options;
  fs::path database_path;
  std::atomic<bool> ready{false};
  mutable std::mutex write_mu;
  mutable std::mutex registry_mu;
  mutable std::mutex gc_run_mu;
  std::mutex gc_wait_mu;
  std::condition_variable gc_cv;
  std::atomic<bool> gc_stop{false};
  std::thread gc_thread;
  std::unordered_map<std::string,
                     std::weak_ptr<const CacheEntryState>>
      by_key;
  std::unordered_map<std::string,
                     std::weak_ptr<const CacheEntryState>>
      by_file;
  std::unordered_set<std::string> pending_files;
};

// 可写条目：临时文件 -> commit 时 rename 到版本化正式文件 -> DB 指针。
// 写对象在 commit 前不注册 refcount；commit 成功后才进入 weak registry。
class CacheWriteObject final : public CacheObject {
public:
  CacheWriteObject(std::shared_ptr<CacheLibrary::Core> core, std::string key,
                   std::string type, std::string cache_tag)
      : core_(std::move(core)), key_(std::move(key)), type_(std::move(type)),
        cache_tag_(std::move(cache_tag)) {}

  ~CacheWriteObject() override {
    if (!committed_) {
      abort();
    }
  }

  std::string key() const override { return key_; }
  std::string type() const override { return type_; }
  std::int64_t size() const override { return bytes_; }
  std::string mime_type() const override { return mime_; }
  std::string cache_tag() const override { return cache_tag_; }

  Status write(const std::byte *data, std::size_t size) override {
    if (committed_) {
      return Status::failure(cacheError(
          ErrorCode::Unsupported, "cache entry is read-only after commit"));
    }
    if (aborted_) {
      return Status::failure(
          cacheError(ErrorCode::Cancelled, "cache object was aborted"));
    }
    if (failed_) {
      return Status::failure(
          cacheError(ErrorCode::Internal, "cache object has failed"));
    }
    if (size == 0) {
      return Status::success();
    }
    if (data == nullptr) {
      return Status::failure(cacheError(ErrorCode::InvalidRequest,
                                        "cache write with null data"));
    }

    std::string error;
    if (!ensureTempFile(error)) {
      return Status::failure(cacheError(ErrorCode::Internal, error));
    }
    if (!output_.is_open()) {
      output_.open(temp_path_, std::ios::binary | std::ios::app);
      if (!output_) {
        failed_ = true;
        removeFiles();
        return Status::failure(cacheError(
            ErrorCode::Internal, "cannot open cache temp file"));
      }
    }

    output_.write(reinterpret_cast<const char *>(data),
                  static_cast<std::streamsize>(size));
    if (!output_) {
      failed_ = true;
      output_.close();
      removeFiles();
      return Status::failure(
          cacheError(ErrorCode::Internal, "cache file write failed"));
    }
    bytes_ += static_cast<std::int64_t>(size);
    return Status::success();
  }

  Status commit(std::string mime_type) override {
    if (committed_) {
      return Status::success();
    }
    if (aborted_) {
      return Status::failure(
          cacheError(ErrorCode::Cancelled, "cache object was aborted"));
    }
    if (failed_) {
      return Status::failure(
          cacheError(ErrorCode::Internal, "cache object has failed"));
    }

    // 覆盖冲突：旧条目还有别的 live reader 时，不替换、不删除旧文件。
    if (core_->hasLiveReader(key_)) {
      return Status::failure(cacheError(
          ErrorCode::Conflict, "cache entry has live readers"));
    }

    std::string error;
    if (!renamed_) {
      if (!ensureTempFile(error)) {
        return Status::failure(cacheError(ErrorCode::Internal, error));
      }
      if (!flushOutput(error)) {
        removeFiles();
        return Status::failure(cacheError(ErrorCode::Internal, error));
      }
    }

    if (final_path_.empty()) {
      const std::string prefix =
          key_.size() >= 2 ? key_.substr(0, 2) : std::string("00");
      final_path_ = core_->options.directory / "objects" / prefix /
                    (key_ + "." + randomHex(16));
    }

    if (!renamed_) {
      std::error_code ec;
      fs::create_directories(final_path_.parent_path(), ec);
      if (ec) {
        return Status::failure(cacheError(
            ErrorCode::Internal,
            "cannot create cache object directory: " + ec.message()));
      }
      const std::string pending = canonicalString(final_path_);
      core_->markPending(pending);
      fs::rename(temp_path_, final_path_, ec);
      if (ec) {
        core_->clearPending(pending);
        return Status::failure(cacheError(
            ErrorCode::Internal, "cannot publish cache file: " + ec.message()));
      }
      renamed_ = true;
      temp_path_.clear();
    }

    const std::int64_t now = nowSeconds();
    try {
      db::Session &database = openDb(core_->database_path);
      std::lock_guard<std::mutex> lock(core_->write_mu);
      database.execute(
          "INSERT INTO cache_entries(key, type, cache_file, bytes, "
          "mime_type, cache_tag, created_at, last_hit_at) "
          "VALUES(?, ?, ?, ?, ?, ?, ?, ?) "
          "ON CONFLICT(key) DO UPDATE SET "
          "type=excluded.type, cache_file=excluded.cache_file, "
          "bytes=excluded.bytes, mime_type=excluded.mime_type, "
          "cache_tag=excluded.cache_tag, last_hit_at=excluded.last_hit_at",
          {key_, type_, final_path_.string(), bytes_, mime_type, cache_tag_,
           now, now});
    } catch (const std::exception &ex) {
      return Status::failure(cacheError(
          ErrorCode::Internal,
          std::string("cache commit database failed: ") + ex.what()));
    }

    auto state = std::make_shared<CacheEntryState>();
    state->key = key_;
    state->type = type_;
    state->cache_file = final_path_.string();
    state->mime_type = mime_type;
    state->cache_tag = cache_tag_;
    state->bytes = bytes_;
    std::shared_ptr<const CacheEntryState> const_state = state;
    state_ = core_->publishState(const_state);
    mime_ = std::move(mime_type);
    committed_ = true;
    return Status::success();
  }

  void abort() override {
    if (committed_) {
      return;
    }
    aborted_ = true;
    if (output_.is_open()) {
      output_.close();
    }
    removeFiles();
  }

  Result<std::unique_ptr<ByteStream>> open_read() const override {
    if (!committed_ || !state_) {
      return Result<std::unique_ptr<ByteStream>>::failure(cacheError(
          ErrorCode::NotFound, "cache entry is not committed"));
    }
    return makeCacheReadStream(state_);
  }

  std::optional<std::string> path() const override {
    if (!committed_) {
      return std::nullopt;
    }
    return final_path_.string();
  }

private:
  bool ensureTempFile(std::string &error) {
    if (!temp_path_.empty()) {
      std::error_code ec;
      if (fs::is_regular_file(temp_path_, ec) && !ec) {
        return true;
      }
    }
    const fs::path tmp_dir = core_->options.directory / "tmp";
    std::error_code ec;
    fs::create_directories(tmp_dir, ec);
    if (ec) {
      failed_ = true;
      error = "cannot create cache tmp directory: " + ec.message();
      return false;
    }
    const fs::path candidate = tmp_dir / (randomHex(16) + ".part");
    std::ofstream probe(candidate, std::ios::binary | std::ios::trunc);
    if (!probe) {
      failed_ = true;
      error = "cannot create cache temp file";
      return false;
    }
    probe.close();
    temp_path_ = candidate;
    return true;
  }

  bool flushOutput(std::string &error) {
    if (!output_.is_open()) {
      return true;
    }
    output_.flush();
    if (!output_) {
      failed_ = true;
      error = "cache file flush failed";
      return false;
    }
    output_.close();
    if (output_.fail()) {
      failed_ = true;
      error = "cache file close failed";
      return false;
    }
    return true;
  }

  void removeFiles() {
    std::error_code ec;
    if (!temp_path_.empty()) {
      fs::remove(temp_path_, ec);
      temp_path_.clear();
    }
    if (!final_path_.empty()) {
      core_->clearPending(canonicalString(final_path_));
      fs::remove(final_path_, ec);
    }
  }

  std::shared_ptr<CacheLibrary::Core> core_;
  std::string key_;
  std::string type_;
  std::string cache_tag_;
  std::string mime_;
  std::ofstream output_;
  fs::path temp_path_;
  fs::path final_path_;
  std::int64_t bytes_ = 0;
  std::shared_ptr<const CacheEntryState> state_;
  bool committed_ = false;
  bool aborted_ = false;
  bool failed_ = false;
  bool renamed_ = false;
};

namespace {

// 未命中时的 tee 写流。source 懒打开；任意缓存失败都不影响客户端字节。
class CacheWriteStream final : public ByteStream {
public:
  CacheWriteStream(std::shared_ptr<CacheObject> cache,
                   SourceFactory source_factory, std::string mime_type)
      : cache_(std::move(cache)), source_factory_(std::move(source_factory)),
        mime_(std::move(mime_type)) {}

  ~CacheWriteStream() override {
    if (cache_ && !cache_done_) {
      cache_->abort();
    }
  }

  StreamInfo info() const override {
    const Status status = ensureSource();
    if (!status.ok()) {
      StreamInfo info;
      info.mime_type = mime_;
      info.size_bytes = -1;
      info.seekable = true;
      return info;
    }
    return source_->info();
  }

  Status prepare() override {
    Status status = ensureSource();
    if (!status.ok()) {
      return status;
    }
    status = source_->prepare();
    if (status.ok()) {
      refreshContentLength();
    }
    return status;
  }

  Result<std::vector<std::byte>> read(std::size_t max_bytes) override {
    if (cancelled_) {
      return Result<std::vector<std::byte>>::failure(
          cacheError(ErrorCode::Cancelled, "cache write stream was cancelled"));
    }
    Status status = ensureSource();
    if (!status.ok()) {
      return Result<std::vector<std::byte>>::failure(status.error());
    }
    if (max_bytes == 0) {
      return Result<std::vector<std::byte>>::success({});
    }

    started_ = true;
    auto chunk = source_->read(max_bytes);
    if (!chunk.ok()) {
      abortCache();
      return chunk;
    }
    if (chunk.value().empty()) {
      commitCache();
      return chunk;
    }

    if (cache_ && !cache_done_ && !bypassed_) {
      const Status wrote =
          cache_->write(chunk.value().data(), chunk.value().size());
      if (!wrote.ok()) {
        // 磁盘满/IO 错误：缓存放弃，但客户端字节继续流动。
        std::cerr << "[cache] tee write failed: " << wrote.error().message
                  << '\n';
        abortCache();
      }
    }

    bytes_written_ += static_cast<std::int64_t>(chunk.value().size());
    refreshContentLength();
    if (cache_ && !cache_done_ && !bypassed_ && content_length_ >= 0 &&
        bytes_written_ == content_length_) {
      commitCache();
    }
    return chunk;
  }

  Status seek(std::int64_t offset) override {
    if (offset == 0 && !started_) {
      const Status status = ensureSource();
      if (!status.ok()) {
        return status;
      }
      return source_->seek(0);
    }

    // 非零 seek 或读后 seek：缓存内容不再能代表客户端读到的字节。
    bypassed_ = true;
    abortCache();
    const Status status = ensureSource();
    if (!status.ok()) {
      return status;
    }
    return source_->seek(offset);
  }

  void cancel() override {
    cancelled_ = true;
    abortCache();
    if (source_) {
      source_->cancel();
    }
  }

  std::optional<std::string> local_path() const override {
    return std::nullopt;
  }

private:
  Status ensureSource() const {
    if (source_) {
      return Status::success();
    }
    if (source_failed_) {
      return Status::failure(source_error_);
    }
    source_failed_ = true;
    source_error_ = cacheError(ErrorCode::Internal, "no source factory");
    try {
      if (source_factory_) {
        auto opened = source_factory_();
        if (opened.ok() && opened.value()) {
          source_ = std::move(opened).value();
          source_failed_ = false;
          return Status::success();
        }
        if (!opened.ok()) {
          source_error_ = opened.error();
        } else {
          source_error_ = cacheError(ErrorCode::Internal,
                                     "source factory returned null stream");
        }
      }
    } catch (const std::exception &ex) {
      source_error_ = cacheError(
          ErrorCode::Internal,
          std::string("source factory failed: ") + ex.what());
    }
    return Status::failure(source_error_);
  }

  void refreshContentLength() {
    if (!source_) {
      return;
    }
    const StreamInfo info = source_->info();
    if (info.size_bytes >= 0) {
      content_length_ = info.size_bytes;
    }
  }

  void commitCache() {
    if (!cache_ || cache_done_) {
      return;
    }
    cache_done_ = true;
    const Status status = cache_->commit(mime_);
    if (!status.ok()) {
      // EOF/长度命中时 commit 失败只记日志；客户端已经收到全部字节。
      std::cerr << "[cache] tee commit failed: " << status.error().message
                << '\n';
      cache_->abort();
      cache_.reset();
    }
  }

  void abortCache() {
    if (cache_ && !cache_done_) {
      cache_->abort();
    }
    cache_.reset();
    cache_done_ = true;
  }

  std::shared_ptr<CacheObject> cache_;
  SourceFactory source_factory_;
  std::string mime_;
  mutable std::unique_ptr<ByteStream> source_;
  mutable Error source_error_ =
      cacheError(ErrorCode::Internal, "no source");
  mutable bool source_failed_ = false;
  std::int64_t content_length_ = -1;
  std::int64_t bytes_written_ = 0;
  bool started_ = false;
  bool bypassed_ = false;
  bool cache_done_ = false;
  bool cancelled_ = false;
};

} // namespace

CacheLibrary::CacheLibrary(CacheLibraryOptions options)
    : core_(std::make_shared<Core>(std::move(options))) {
  core_->database_path = core_->options.database_path.empty()
                             ? core_->options.directory / "cache.db"
                             : core_->options.database_path;
}

CacheLibrary::~CacheLibrary() { shutdown(); }

bool CacheLibrary::init(std::string &error) {
  if (core_->ready.load()) {
    return true;
  }
  if (!core_->options.enabled) {
    core_->ready.store(true);
    return true;
  }

  std::error_code ec;
  if (!core_->options.directory.empty()) {
    const fs::path absolute = fs::absolute(core_->options.directory, ec);
    if (ec) {
      error = "cannot resolve cache directory: " + ec.message();
      return false;
    }
    core_->options.directory = absolute;
    fs::create_directories(core_->options.directory, ec);
    if (ec) {
      error = "cannot create cache directory: " + ec.message();
      return false;
    }
    fs::create_directories(core_->options.directory / "tmp", ec);
    if (ec) {
      error = "cannot create cache tmp directory: " + ec.message();
      return false;
    }
    fs::create_directories(core_->options.directory / "objects", ec);
    if (ec) {
      error = "cannot create cache objects directory: " + ec.message();
      return false;
    }
  }

  if (core_->database_path.empty()) {
    error = "cache database path is empty";
    return false;
  }
  const fs::path absolute_db = fs::absolute(core_->database_path, ec);
  if (ec) {
    error = "cannot resolve cache database path: " + ec.message();
    return false;
  }
  core_->database_path = absolute_db;
  const fs::path parent = core_->database_path.parent_path();
  if (!parent.empty()) {
    fs::create_directories(parent, ec);
    if (ec) {
      error = "cannot create cache database directory: " + ec.message();
      return false;
    }
  }

  try {
    db::Session &database = openDb(core_->database_path);
    ensureSchema(database);
  } catch (const std::exception &ex) {
    error = std::string("cannot initialize cache database: ") + ex.what();
    return false;
  }

  core_->ready.store(true);
  if (core_->options.gc_interval_seconds > 0) {
    const int interval = core_->options.gc_interval_seconds;
    core_->gc_stop.store(false);
    core_->gc_thread = std::thread([this, interval]() {
      while (true) {
        std::unique_lock<std::mutex> lock(core_->gc_wait_mu);
        if (core_->gc_cv.wait_for(lock, std::chrono::seconds(interval),
                                  [this]() { return core_->gc_stop.load(); })) {
          break;
        }
        lock.unlock();
        gc();
      }
    });
  }
  return true;
}

void CacheLibrary::shutdown() {
  core_->gc_stop.store(true);
  core_->gc_cv.notify_all();
  if (core_->gc_thread.joinable()) {
    core_->gc_thread.join();
  }
  core_->ready.store(false);
}

bool CacheLibrary::ready() const noexcept { return core_->ready.load(); }

bool CacheLibrary::enabled() const noexcept { return core_->options.enabled; }

const std::filesystem::path &CacheLibrary::database_path() const noexcept {
  return core_->database_path;
}

Result<std::shared_ptr<const CacheObject>>
CacheLibrary::match(const ImageCacheDescriptor &desc) {
  if (!core_->ready.load()) {
    return Result<std::shared_ptr<const CacheObject>>::failure(
        cacheError(ErrorCode::Internal, "cache library is not initialized"));
  }
  if (!core_->options.enabled) {
    return Result<std::shared_ptr<const CacheObject>>::failure(
        cacheError(ErrorCode::NotFound, "cache library is disabled"));
  }

  try {
    const std::string key = image_cache_key(desc);
    const std::string type(kImageCacheType);
    db::Session &database = openDb(core_->database_path);
    const std::optional<CacheRow> row = lookupRow(database, key, type);
    if (!row) {
      return Result<std::shared_ptr<const CacheObject>>::failure(
          cacheError(ErrorCode::NotFound, "cache entry not found"));
    }

    const fs::path path = resolvePath(core_->options.directory, row->cache_file);
    std::error_code ec;
    if (!fs::is_regular_file(path, ec) || ec) {
      // 文件被外部删掉：清掉悬空行，按 miss 处理。
      {
        std::lock_guard<std::mutex> lock(core_->write_mu);
        database.execute(
            "DELETE FROM cache_entries WHERE key=? AND type=?", {key, type});
      }
      return Result<std::shared_ptr<const CacheObject>>::failure(
          cacheError(ErrorCode::NotFound, "cache file is missing"));
    }

    const std::int64_t now = nowSeconds();
    {
      std::lock_guard<std::mutex> lock(core_->write_mu);
      database.execute(
          "UPDATE cache_entries SET last_hit_at=? WHERE key=? AND type=?",
          {now, key, type});
    }

    const auto state = core_->acquireState(*row, path);
    std::shared_ptr<const CacheObject> object =
        std::make_shared<const StoredCacheObject>(state);
    return Result<std::shared_ptr<const CacheObject>>::success(
        std::move(object));
  } catch (const std::exception &ex) {
    return Result<std::shared_ptr<const CacheObject>>::failure(
        cacheError(ErrorCode::Internal,
                   std::string("cache lookup failed: ") + ex.what()));
  }
}

Result<std::shared_ptr<CacheObject>>
CacheLibrary::create_writer(const ImageCacheDescriptor &desc,
                            Overwrite overwrite, std::string cache_tag) {
  if (!core_->ready.load()) {
    return Result<std::shared_ptr<CacheObject>>::failure(
        cacheError(ErrorCode::Internal, "cache library is not initialized"));
  }
  if (!core_->options.enabled) {
    return Result<std::shared_ptr<CacheObject>>::failure(
        cacheError(ErrorCode::Unsupported, "cache library is disabled"));
  }

  try {
    const std::string key = image_cache_key(desc);
    const std::string type(kImageCacheType);
    db::Session &database = openDb(core_->database_path);
    const std::optional<CacheRow> row = lookupRow(database, key, type);
    if (row && overwrite == Overwrite::No) {
      const fs::path path =
          resolvePath(core_->options.directory, row->cache_file);
      std::error_code ec;
      if (fs::is_regular_file(path, ec) && !ec) {
        return Result<std::shared_ptr<CacheObject>>::failure(
            cacheError(ErrorCode::Conflict, "cache entry already exists"));
      }
      // 悬空行允许被新条目替换。
      std::lock_guard<std::mutex> lock(core_->write_mu);
      database.execute("DELETE FROM cache_entries WHERE key=? AND type=?",
                       {key, type});
    }

    std::shared_ptr<CacheObject> object =
        std::make_shared<CacheWriteObject>(core_, key, type,
                                           std::move(cache_tag));
    return Result<std::shared_ptr<CacheObject>>::success(std::move(object));
  } catch (const std::exception &ex) {
    return Result<std::shared_ptr<CacheObject>>::failure(
        cacheError(ErrorCode::Internal,
                   std::string("cache create failed: ") + ex.what()));
  }
}

Result<std::shared_ptr<CacheObject>>
CacheLibrary::create(const ImageCacheDescriptor &desc, Overwrite overwrite) {
  return create_writer(desc, overwrite, {});
}

Result<std::unique_ptr<ByteStream>>
CacheLibrary::open(const ImageCacheDescriptor &desc,
                   std::string expected_cache_tag,
                   SourceFactory source_factory, std::string mime_type) {
  if (!core_->ready.load()) {
    return Result<std::unique_ptr<ByteStream>>::failure(
        cacheError(ErrorCode::Internal, "cache library is not initialized"));
  }
  if (!core_->options.enabled) {
    // 缓存关闭时直接回源，调用方行为与未接入缓存一致。
    if (!source_factory) {
      return Result<std::unique_ptr<ByteStream>>::failure(
          cacheError(ErrorCode::Internal, "no source factory"));
    }
    try {
      return source_factory();
    } catch (const std::exception &ex) {
      return Result<std::unique_ptr<ByteStream>>::failure(cacheError(
          ErrorCode::Internal,
          std::string("source factory failed: ") + ex.what()));
    }
  }

  // 先把命中句柄释放掉，再创建写对象；写者自己的 match 句柄绝不能计入
  // commit 冲突的 refcount。
  {
    auto matched = match(desc);
    if (matched.ok()) {
      std::shared_ptr<const CacheObject> object =
          std::move(matched).value();
      if (expected_cache_tag.empty() ||
          object->cache_tag() == expected_cache_tag) {
        return object->open_read();
      }
    }
  }

  auto writer = create_writer(desc, Overwrite::Yes, expected_cache_tag);
  if (!writer.ok()) {
    return Result<std::unique_ptr<ByteStream>>::failure(writer.error());
  }
  std::unique_ptr<ByteStream> stream(new CacheWriteStream(
      std::move(writer).value(), std::move(source_factory), std::move(mime_type)));
  return Result<std::unique_ptr<ByteStream>>::success(std::move(stream));
}

void CacheLibrary::gc() {
  if (!core_->ready.load() || !core_->options.enabled) {
    return;
  }
  std::lock_guard<std::mutex> gc_lock(core_->gc_run_mu);

  try {
    db::Session &database = openDb(core_->database_path);
    const std::int64_t now = nowSeconds();
    const std::string type(kImageCacheType);

    if (core_->options.ttl_days > 0) {
      const std::int64_t cutoff =
          now - static_cast<std::int64_t>(core_->options.ttl_days) * 86400;
      struct Victim {
        std::string key;
        std::string cache_file;
      };
      std::vector<Victim> victims;
      {
        const db::ResultSet result = database.query(
            "SELECT key, cache_file FROM cache_entries "
            "WHERE type=? AND last_hit_at < ?",
            {type, cutoff});
        victims.reserve(result.rows.size());
        for (const db::Row &row : result.rows) {
          victims.push_back({textAt(row, 0), textAt(row, 1)});
        }
      }
      for (const Victim &victim : victims) {
        if (core_->hasLiveReader(victim.key)) {
          continue;
        }
        std::lock_guard<std::mutex> lock(core_->write_mu);
        database.execute("DELETE FROM cache_entries WHERE key=?",
                         {victim.key});
        removeOwnedFile(core_->options.directory, victim.cache_file);
      }
    }

    if (core_->options.max_bytes > 0) {
      struct Entry {
        std::string key;
        std::string cache_file;
        std::int64_t bytes = 0;
      };
      std::vector<Entry> entries;
      std::uintmax_t total = 0;
      {
        const db::ResultSet result = database.query(
            "SELECT key, cache_file, bytes FROM cache_entries "
            "WHERE type=? ORDER BY last_hit_at ASC",
            {type});
        entries.reserve(result.rows.size());
        for (const db::Row &row : result.rows) {
          Entry entry;
          entry.key = textAt(row, 0);
          entry.cache_file = textAt(row, 1);
          entry.bytes = intAt(row, 2);
          total += static_cast<std::uintmax_t>(entry.bytes);
          entries.push_back(std::move(entry));
        }
      }
      for (const Entry &entry : entries) {
        if (total <= core_->options.max_bytes) {
          break;
        }
        if (core_->hasLiveReader(entry.key)) {
          continue;
        }
        {
          std::lock_guard<std::mutex> lock(core_->write_mu);
          database.execute("DELETE FROM cache_entries WHERE key=?",
                           {entry.key});
        }
        removeOwnedFile(core_->options.directory, entry.cache_file);
        const std::uintmax_t bytes = static_cast<std::uintmax_t>(entry.bytes);
        total = bytes >= total ? 0 : total - bytes;
      }
    }

    // 删除没有 DB 指针、也没有 live reader/pending writer 的旧版本文件。
    std::set<std::string> referenced;
    {
      const db::ResultSet result =
          database.query("SELECT cache_file FROM cache_entries", {});
      for (const db::Row &row : result.rows) {
        referenced.insert(
            canonicalString(resolvePath(core_->options.directory, textAt(row, 0))));
      }
    }
    const std::set<std::string> live = core_->liveFiles();
    const fs::path objects = core_->options.directory / "objects";
    std::error_code ec;
    fs::recursive_directory_iterator it(objects, ec);
    const fs::recursive_directory_iterator end;
    for (; !ec && it != end; it.increment(ec)) {
      std::error_code entry_ec;
      if (!it->is_regular_file(entry_ec)) {
        continue;
      }
      const std::string path = canonicalString(it->path());
      if (referenced.find(path) == referenced.end() &&
          live.find(path) == live.end()) {
        std::error_code remove_ec;
        fs::remove(it->path(), remove_ec);
      }
    }

    // 未提交的临时文件只清理明显陈旧的，避免误删正在进行的首读。
    const fs::path tmp = core_->options.directory / "tmp";
    const auto cutoff_time =
        fs::file_time_type::clock::now() - std::chrono::hours(24);
    for (fs::directory_iterator tmp_it(tmp, ec), tmp_end; !ec && tmp_it != tmp_end;
         tmp_it.increment(ec)) {
      std::error_code file_ec;
      if (!tmp_it->is_regular_file(file_ec)) {
        continue;
      }
      const auto modified = fs::last_write_time(tmp_it->path(), file_ec);
      if (!file_ec && modified < cutoff_time) {
        fs::remove(tmp_it->path(), file_ec);
      }
    }
  } catch (const std::exception &ex) {
    std::cerr << "[cache] gc failed: " << ex.what() << '\n';
  }
}

Stats CacheLibrary::stats() const {
  Stats result;
  if (!core_->ready.load() || !core_->options.enabled) {
    return result;
  }
  try {
    db::Session &database = openDb(core_->database_path);
    const db::ResultSet query = database.query(
        "SELECT COUNT(*), COALESCE(SUM(bytes), 0) FROM cache_entries");
    if (!query.rows.empty()) {
      result.entries =
          static_cast<std::uint64_t>(intAt(query.rows.front(), 0));
      result.bytes = static_cast<std::uintmax_t>(intAt(query.rows.front(), 1));
    }
  } catch (const std::exception &) {
  }
  return result;
}

} // namespace media_library
