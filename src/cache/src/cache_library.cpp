#include "cache/cache_library.h"

#include "cache/sha256.h"
#include "db/db.h"
#include "io/file_stream.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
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

std::int64_t nowMillis() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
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

// 文件表：一行代表磁盘上一份按内容寻址的文件，被任意多个 descriptor 共享。
struct CacheFileRow {
  std::string content_sha256;
  std::string cache_file;
  std::int64_t bytes = 0;
  std::int64_t created_at = 0;
  std::int64_t last_hit_at = 0;
};

// descriptor 表：一行代表一次「缓存什么」的查询，指向文件表的一行。
struct CacheDescriptorRow {
  std::string key;
  std::string type;
  std::string mime_type;
  std::string content_sha256;
  std::int64_t created_at = 0;
  std::string etag;
  bool invalid = false;
  std::int64_t validated_at = 0;
};

std::optional<CacheDescriptorRow>
lookupDescriptor(db::Session &database, const std::string &key,
                 const std::string &type) {
  const db::ResultSet result = database.query(
      "SELECT key, type, mime_type, content_sha256, created_at, etag, "
      "invalid, validated_at "
      "FROM cache_descriptors WHERE key=? AND type=?",
      {key, type});
  if (result.rows.empty()) {
    return std::nullopt;
  }
  const db::Row &row = result.rows.front();
  CacheDescriptorRow entry;
  entry.key = textAt(row, 0);
  entry.type = textAt(row, 1);
  entry.mime_type = textAt(row, 2);
  entry.content_sha256 = textAt(row, 3);
  entry.created_at = intAt(row, 4);
  entry.etag = textAt(row, 5);
  entry.invalid = intAt(row, 6) != 0;
  entry.validated_at = intAt(row, 7);
  return entry;
}

std::optional<CacheFileRow> lookupFile(db::Session &database,
                                       const std::string &content_sha256) {
  const db::ResultSet result = database.query(
      "SELECT content_sha256, cache_file, bytes, created_at, last_hit_at "
      "FROM cache_files WHERE content_sha256=?",
      {content_sha256});
  if (result.rows.empty()) {
    return std::nullopt;
  }
  const db::Row &row = result.rows.front();
  CacheFileRow entry;
  entry.content_sha256 = textAt(row, 0);
  entry.cache_file = textAt(row, 1);
  entry.bytes = intAt(row, 2);
  entry.created_at = intAt(row, 3);
  entry.last_hit_at = intAt(row, 4);
  return entry;
}

void ensureSchema(db::Session &database) {
  // 文件按内容寻址，可被多个 descriptor 共享；descriptor 只记录元数据。
  database.exec("CREATE TABLE IF NOT EXISTS cache_files ("
                "content_sha256 TEXT PRIMARY KEY,"
                "cache_file TEXT NOT NULL,"
                "bytes INTEGER NOT NULL,"
                "created_at INTEGER NOT NULL,"
                "last_hit_at INTEGER NOT NULL)");
  database.exec("CREATE TABLE IF NOT EXISTS cache_descriptors ("
                "key TEXT PRIMARY KEY,"
                "type TEXT NOT NULL,"
                "mime_type TEXT NOT NULL DEFAULT '',"
                "content_sha256 TEXT NOT NULL,"
                "created_at INTEGER NOT NULL,"
                "etag TEXT NOT NULL DEFAULT '',"
                "invalid INTEGER NOT NULL DEFAULT 0,"
                "validated_at INTEGER NOT NULL DEFAULT 0)");
  database.exec("CREATE INDEX IF NOT EXISTS idx_cache_files_hit "
                "ON cache_files(last_hit_at)");
  database.exec("CREATE INDEX IF NOT EXISTS idx_cache_descriptors_file "
                "ON cache_descriptors(content_sha256)");
}

// 文件级引用表：句柄通过 RAII 的 FileRef 计数，GC 只清理没有句柄的文件。
// 与 descriptor 无关，因为同一份内容可能被多个 descriptor 共享。
class FileRefTable {
public:
  std::shared_ptr<const std::string> acquire(const std::string &path) {
    const std::string key = canonicalString(path);
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = refs_.find(key);
    if (it != refs_.end()) {
      if (auto live = it->second.lock()) {
        return live;
      }
    }
    auto ref = std::make_shared<const std::string>(key);
    refs_[key] = ref;
    return ref;
  }

  // 表中只保留 weak_ptr，自己 lock 一份算出 use_count：>1 说明还有句柄。
  bool referenced(const std::string &path) const {
    const std::string key = canonicalString(path);
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = refs_.find(key);
    if (it == refs_.end()) {
      return false;
    }
    const auto live = it->second.lock();
    if (!live) {
      refs_.erase(it);
      return false;
    }
    return live.use_count() > 1;
  }

  std::set<std::string> liveFiles() const {
    std::set<std::string> files;
    std::lock_guard<std::mutex> lock(mu_);
    for (auto it = refs_.begin(); it != refs_.end();) {
      const auto live = it->second.lock();
      if (!live) {
        it = refs_.erase(it);
        continue;
      }
      files.insert(it->first);
      ++it;
    }
    return files;
  }

private:
  mutable std::mutex mu_;
  mutable std::unordered_map<std::string,
                             std::weak_ptr<const std::string>>
      refs_;
};

// 已发布条目的共享状态。所有句柄（CacheObject / 读流）持有它；
// 库内注册表只保留 weak_ptr，因此 use_count() > 1 即代表还有 live reader。
//
// file_ref 是文件级引用（FileRefTable 的 strong 句柄）：同一 descriptor 的
// 多个句柄共享同一份状态，因此文件只算一次引用。
struct CacheEntryState {
  std::string key;
  std::string type;
  std::string cache_file;
  std::string mime_type;
  std::string content_sha256;
  std::int64_t bytes = 0;
  // 上游/内容校验器；空表示未知。
  std::string etag;
  // invalid=1 表示上游已确认变化，等下一次 open 回源覆盖。
  std::shared_ptr<std::atomic<bool>> invalidated =
      std::make_shared<std::atomic<bool>>(false);
  // 文件级引用：句柄活着期间阻止 GC 清理该文件。
  std::shared_ptr<const std::string> file_ref;
};

bool sameEntry(const std::shared_ptr<const CacheEntryState> &state,
               const CacheEntryState &other) {
  return state->key == other.key && state->cache_file == other.cache_file &&
         state->bytes == other.bytes && state->mime_type == other.mime_type &&
         state->content_sha256 == other.content_sha256;
}

class CacheReadStream final : public musicd::io::IByteReader,
                              public musicd::io::IStreamMetadata,
                              public musicd::io::ISeekableReader {
public:
  CacheReadStream(std::shared_ptr<const CacheEntryState> state,
                  std::unique_ptr<musicd::io::IByteReader> inner)
      : state_(std::move(state)), inner_(std::move(inner)) {}

  musicd::io::StreamInfo info() const override {
    musicd::io::StreamInfo out;
    if (auto *metadata = musicd::io::as_stream_metadata(inner_.get())) {
      out = metadata->info();
    }
    if (!state_->etag.empty()) {
      out.etag = state_->etag;
    }
    return out;
  }
  Status prepare() override {
    if (auto *metadata = musicd::io::as_stream_metadata(inner_.get())) {
      return metadata->prepare();
    }
    return Status::failure(
        Error::make(ErrorCode::Internal, "stream lacks metadata capability"));
  }
  Result<std::size_t, musicd::io::ByteIoError>
  read(musicd::io::ByteSpan buffer) override {
    return inner_->read(buffer);
  }
  Result<void, musicd::io::ByteIoError> seek(std::int64_t offset) override {
    if (auto *seekable = musicd::io::as_seekable(inner_.get())) {
      return seekable->seek(offset);
    }
    return Result<void, musicd::io::ByteIoError>::failure(
        musicd::io::ByteIoError::InvalidArgument);
  }
  void abort() noexcept override { inner_->abort(); }

  // 缓存读流永远不走 Drogon 的零拷贝文件路径：否则 HTTP 层会绕过
  // CacheReadStream，引用计数也不再保护文件。故不实现 ILocalPath。

private:
  std::shared_ptr<const CacheEntryState> state_;
  std::unique_ptr<musicd::io::IByteReader> inner_;
};

Result<std::unique_ptr<musicd::io::IByteReader>>
makeCacheReadStream(std::shared_ptr<const CacheEntryState> state) {
  auto opened =
      musicd::io::make_file_stream(state->cache_file, state->mime_type);
  if (!opened.ok()) {
    return Result<std::unique_ptr<musicd::io::IByteReader>>::failure(
        opened.error());
  }
  std::unique_ptr<musicd::io::IByteReader> stream(
      new CacheReadStream(std::move(state), std::move(opened).value()));
  return Result<std::unique_ptr<musicd::io::IByteReader>>::success(
      std::move(stream));
}

class StoredCacheObject final : public CacheObject {
public:
  explicit StoredCacheObject(std::shared_ptr<const CacheEntryState> state)
      : state_(std::move(state)) {}

  std::string key() const override { return state_->key; }
  std::string type() const override { return state_->type; }
  std::int64_t size() const override { return state_->bytes; }
  std::string mime_type() const override { return state_->mime_type; }
  std::string etag() const override { return state_->etag; }
  bool invalidated() const override { return state_->invalidated->load(); }

  Status write(const std::byte *, std::size_t) override {
    return Status::failure(
        cacheError(ErrorCode::Unsupported, "cache entry is read-only"));
  }

  // 已提交对象的 commit 是幂等 no-op。
  Status commit(std::string, std::string) override { return Status::success(); }

  void abort() override {}

  Result<std::unique_ptr<musicd::io::IByteReader>> open_read() const override {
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
  acquireState(const CacheDescriptorRow &row, const CacheFileRow &file,
               const fs::path &path) {
    {
      std::lock_guard<std::mutex> lock(registry_mu);
      const auto it = by_key.find(row.key);
      if (it != by_key.end()) {
        const auto live = it->second.lock();
        if (live && live->content_sha256 == row.content_sha256 &&
            live->cache_file == path.string() &&
            live->mime_type == row.mime_type) {
          return live;
        }
      }
    }
    CacheEntryState candidate;
    candidate.key = row.key;
    candidate.type = row.type;
    candidate.cache_file = path.string();
    candidate.mime_type = row.mime_type;
    candidate.content_sha256 = row.content_sha256;
    candidate.etag = row.etag;
    candidate.invalidated = std::make_shared<std::atomic<bool>>(row.invalid);
    candidate.bytes = file.bytes;
    candidate.file_ref = file_refs.acquire(candidate.cache_file);
    const auto state = std::make_shared<const CacheEntryState>(std::move(candidate));
    std::lock_guard<std::mutex> lock(registry_mu);
    by_key[row.key] = state;
    return state;
  }

  // 返回真正被注册的状态：如果并发 match 已经为同一版本创建了状态，
  // commit 复用它，避免同一版本出现两个独立 refcount。
  std::shared_ptr<const CacheEntryState>
  publishState(const std::shared_ptr<const CacheEntryState> &candidate) {
    std::lock_guard<std::mutex> lock(registry_mu);
    pending_files.erase(canonicalString(candidate->cache_file));
    const auto it = by_key.find(candidate->key);
    if (it != by_key.end()) {
      const auto live = it->second.lock();
      if (live && sameEntry(live, *candidate)) {
        return live;
      }
    }
    by_key[candidate->key] = candidate;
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

  bool fileReferenced(const std::string &path) const {
    return file_refs.referenced(path);
  }

  std::set<std::string> liveFiles() const {
    std::set<std::string> files = file_refs.liveFiles();
    std::lock_guard<std::mutex> lock(registry_mu);
    files.insert(pending_files.begin(), pending_files.end());
    return files;
  }

  // ---- 缓存再验证 ------------------------------------------------------

  void enqueueValidation(const std::string &key,
                         const CacheValidator &validator) {
    if (!validator) {
      return;
    }
    {
      std::lock_guard<std::mutex> lock(jobs_mu);
      const std::size_t capacity = options.revalidate_queue_capacity;
      if (options.revalidate_workers <= 0 || jobs_stop.load() ||
          inflight.count(key) != 0 ||
          (capacity != 0 && jobs.size() >= capacity)) {
        return;
      }
      inflight.insert(key);
      jobs.push_back(ValidationJob{key, validator});
    }
    jobs_cv.notify_one();
  }

  // 失效条目回源按 key single-flight：后到的请求直接拿旧字节。
  bool beginRefresh(const std::string &key) {
    std::lock_guard<std::mutex> lock(jobs_mu);
    return refreshing.insert(key).second;
  }

  void endRefresh(const std::string &key) {
    std::lock_guard<std::mutex> lock(jobs_mu);
    refreshing.erase(key);
  }

  void applyValidation(const std::string &key,
                       const CacheValidation &result) {
    // 校验失败（拿不到上游校验值）既不标记失效，也不刷新时间：
    // 条目保持 stale，等下一轮再试。
    if (!result.ok) {
      return;
    }
    bool changed = result.changed;
    try {
      db::Session &database = openDb(database_path);
      std::lock_guard<std::mutex> lock(write_mu);
      if (!changed && !result.etag.empty()) {
        const db::ResultSet stored = database.query(
            "SELECT etag FROM cache_descriptors WHERE key=?", {key});
        // 旧条目的 etag 为空表示没有基线，无法证明内容变了。
        if (!stored.rows.empty() && !textAt(stored.rows.front(), 0).empty() &&
            textAt(stored.rows.front(), 0) != result.etag) {
          changed = true;
        }
      }
      database.execute(
          changed ? "UPDATE cache_descriptors SET invalid=1, validated_at=? "
                    "WHERE key=?"
                  : "UPDATE cache_descriptors SET validated_at=? WHERE key=?",
          {nowMillis(), key});
    } catch (const std::exception &ex) {
      std::cerr << "[cache] validation update failed: " << ex.what() << '\n';
      return;
    }
    if (changed) {
      // 仍保留旧 etag 与旧字节，只标记失效，供回源失败时回落。
      std::lock_guard<std::mutex> lock(registry_mu);
      const auto it = by_key.find(key);
      if (const std::shared_ptr<const CacheEntryState> live =
              it != by_key.end() ? it->second.lock() : nullptr) {
        live->invalidated->store(true);
      }
    }
  }

  void runValidationWorker() {
    for (;;) {
      ValidationJob job;
      {
        std::unique_lock<std::mutex> lock(jobs_mu);
        jobs_cv.wait(lock,
                     [this] { return jobs_stop.load() || !jobs.empty(); });
        if (jobs_stop.load()) {
          return;
        }
        job = std::move(jobs.front());
        jobs.pop_front();
      }
      CacheValidation result;
      try {
        if (job.validator) {
          result = job.validator();
        }
      } catch (const std::exception &ex) {
        std::cerr << "[cache] validation failed: " << ex.what() << '\n';
        result = CacheValidation{};
      }
      {
        std::lock_guard<std::mutex> lock(jobs_mu);
        inflight.erase(job.key);
      }
      // 解析不到 URL、HEAD 失败、超时：不刷新 validated_at，下次继续重试。
      if (!result.ok) {
        continue;
      }
      applyValidation(job.key, result);
    }
  }

  void startValidationWorkers() {
    if (options.revalidate_workers <= 0) {
      return;
    }
    jobs_stop.store(false);
    for (int i = 0; i < options.revalidate_workers; ++i) {
      workers.emplace_back([this] { runValidationWorker(); });
    }
  }

  // 不等待队列排空：丢弃未开始任务，只 join 在飞线程。
  void stopValidationWorkers() {
    {
      std::lock_guard<std::mutex> lock(jobs_mu);
      jobs_stop.store(true);
      jobs.clear();
      inflight.clear();
      refreshing.clear();
    }
    jobs_cv.notify_all();
    for (auto &worker : workers) {
      if (worker.joinable()) {
        worker.join();
      }
    }
    workers.clear();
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
  // key -> descriptor state；文件级引用在 FileRefTable 里单独统计。
  std::unordered_map<std::string,
                     std::weak_ptr<const CacheEntryState>>
      by_key;
  FileRefTable file_refs;
  std::unordered_set<std::string> pending_files;

  struct ValidationJob {
    std::string key;
    CacheValidator validator;
  };
  std::mutex jobs_mu;
  std::condition_variable jobs_cv;
  std::deque<ValidationJob> jobs;
  std::unordered_set<std::string> inflight;
  std::unordered_set<std::string> refreshing;
  std::atomic<bool> jobs_stop{false};
  std::vector<std::thread> workers;
};

// 可写条目：临时文件 -> commit 时按内容 SHA-256 发布 -> descriptor 行指向文件行。
// 写对象在 commit 前不注册引用；commit 成功后才进入 weak registry。
class CacheWriteObject final : public CacheObject {
public:
  CacheWriteObject(std::shared_ptr<CacheLibrary::Core> core, std::string key,
                   std::string type)
      : core_(std::move(core)), key_(std::move(key)), type_(std::move(type)) {}

  ~CacheWriteObject() override {
    if (!committed_) {
      abort();
    }
  }

  std::string key() const override { return key_; }
  std::string type() const override { return type_; }
  std::int64_t size() const override { return bytes_; }
  std::string mime_type() const override { return mime_; }
  std::string etag() const override { return etag_; }
  bool invalidated() const override { return false; }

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
        removeTemp();
        return Status::failure(cacheError(
            ErrorCode::Internal, "cannot open cache temp file"));
      }
    }

    output_.write(reinterpret_cast<const char *>(data),
                  static_cast<std::streamsize>(size));
    if (!output_) {
      failed_ = true;
      output_.close();
      removeTemp();
      return Status::failure(
          cacheError(ErrorCode::Internal, "cache file write failed"));
    }
    hasher_.update(data, size);
    bytes_ += static_cast<std::int64_t>(size);
    return Status::success();
  }

  Status commit(std::string mime_type, std::string etag) override {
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

    // 覆盖冲突：同一 descriptor 还有别的 live reader 时，不替换它的视图。
    if (core_->hasLiveReader(key_)) {
      return Status::failure(cacheError(
          ErrorCode::Conflict, "cache entry has live readers"));
    }

    std::string error;
    if (!published_) {
      if (!ensureTempFile(error)) {
        return Status::failure(cacheError(ErrorCode::Internal, error));
      }
      if (!flushOutput(error)) {
        removeTemp();
        return Status::failure(cacheError(ErrorCode::Internal, error));
      }
    }

    // 内容哈希只在 commit 时定稿；同一写对象重试 commit 复用同一结果。
    if (content_sha_.empty()) {
      content_sha_ = hasher_.final_hex();
    }

    const fs::path content_path =
        core_->options.directory / "objects" /
        (content_sha_.size() >= 2 ? content_sha_.substr(0, 2) : "00") /
        content_sha_;

    // 先看是否已有同内容文件：有则丢弃临时文件，直接复用。
    std::optional<CacheFileRow> existing;
    try {
      db::Session &database = openDb(core_->database_path);
      existing = lookupFile(database, content_sha_);
    } catch (const std::exception &ex) {
      return Status::failure(cacheError(
          ErrorCode::Internal,
          std::string("cache commit database failed: ") + ex.what()));
    }

    bool reuse = false;
    if (existing) {
      const fs::path existing_path =
          resolvePath(core_->options.directory, existing->cache_file);
      std::error_code ec;
      reuse = fs::is_regular_file(existing_path, ec) && !ec;
    }

    if (reuse) {
      removeTemp();
      final_path_ = resolvePath(core_->options.directory, existing->cache_file);
      published_ = true;
    } else if (!published_) {
      std::error_code ec;
      fs::create_directories(content_path.parent_path(), ec);
      if (ec) {
        return Status::failure(cacheError(
            ErrorCode::Internal,
            "cannot create cache object directory: " + ec.message()));
      }
      const std::string pending = canonicalString(content_path);
      core_->markPending(pending);
      fs::rename(temp_path_, content_path, ec);
      if (ec) {
        core_->clearPending(pending);
        return Status::failure(cacheError(
            ErrorCode::Internal, "cannot publish cache file: " + ec.message()));
      }
      published_ = true;
      temp_path_.clear();
      // 从内容寻址路径出发，pending 由 publishState 清除。
      core_->clearPending(pending);
      final_path_ = content_path;
    }

    const std::int64_t now = nowSeconds();
    const std::string stored_path = final_path_.string();
    try {
      db::Session &database = openDb(core_->database_path);
      std::lock_guard<std::mutex> lock(core_->write_mu);
      db::Transaction txn(database, db::TransactionMode::Immediate);
      database.execute(
          "INSERT INTO cache_files(content_sha256, cache_file, bytes, "
          "created_at, last_hit_at) VALUES(?, ?, ?, ?, ?) "
          "ON CONFLICT(content_sha256) DO UPDATE SET "
          "cache_file=excluded.cache_file, bytes=excluded.bytes, "
          "last_hit_at=excluded.last_hit_at",
          {content_sha_, stored_path, bytes_, now, now});
      database.execute(
          "INSERT INTO cache_descriptors(key, type, mime_type, "
          "content_sha256, created_at, etag, invalid, validated_at) "
          "VALUES(?, ?, ?, ?, ?, ?, 0, ?) "
          "ON CONFLICT(key) DO UPDATE SET "
          "type=excluded.type, mime_type=excluded.mime_type, "
          "content_sha256=excluded.content_sha256, etag=excluded.etag, "
          "invalid=0, validated_at=excluded.validated_at",
          {key_, type_, mime_type, content_sha_, now, etag, nowMillis()});
      txn.commit();
    } catch (const std::exception &ex) {
      // 文件已发布不回收：留作孤儿由 GC 兜底，重试仍可复用。
      return Status::failure(cacheError(
          ErrorCode::Internal,
          std::string("cache commit database failed: ") + ex.what()));
    }

    CacheEntryState state;
    state.key = key_;
    state.type = type_;
    state.cache_file = stored_path;
    state.mime_type = mime_type;
    state.content_sha256 = content_sha_;
    state.bytes = bytes_;
    state.etag = etag;
    state.file_ref = core_->file_refs.acquire(stored_path);
    auto candidate = std::make_shared<const CacheEntryState>(std::move(state));
    state_ = core_->publishState(candidate);
    mime_ = std::move(mime_type);
    etag_ = std::move(etag);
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
    removeTemp();
  }

  Result<std::unique_ptr<musicd::io::IByteReader>> open_read() const override {
    if (!committed_ || !state_) {
      return Result<std::unique_ptr<musicd::io::IByteReader>>::failure(cacheError(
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
    const fs::path candidate =
        tmp_dir / (key_ + "." + randomHex(16) + ".part");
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

  // 只删未发布的临时文件。正式文件按内容共享，写对象无权删除。
  void removeTemp() {
    if (temp_path_.empty()) {
      return;
    }
    std::error_code ec;
    fs::remove(temp_path_, ec);
    temp_path_.clear();
  }

  std::shared_ptr<CacheLibrary::Core> core_;
  std::string key_;
  std::string type_;
  std::string mime_;
  std::string etag_;
  std::ofstream output_;
  Sha256 hasher_;
  std::string content_sha_;
  fs::path temp_path_;
  fs::path final_path_;
  std::int64_t bytes_ = 0;
  std::shared_ptr<const CacheEntryState> state_;
  bool committed_ = false;
  bool aborted_ = false;
  bool failed_ = false;
  bool published_ = false;
};

namespace {

// 组件内部错误到字节流错误的映射；只用于把懒打开失败透传给调用方。
musicd::io::ByteIoError toByteError(const Error &error) {
  switch (error.code) {
  case ErrorCode::InvalidRequest:
    return musicd::io::ByteIoError::InvalidArgument;
  case ErrorCode::Unsupported:
    return musicd::io::ByteIoError::TooLarge;
  case ErrorCode::ProviderUnavailable:
  case ErrorCode::Timeout:
    return musicd::io::ByteIoError::Disconnected;
  case ErrorCode::Cancelled:
    return musicd::io::ByteIoError::Aborted;
  default:
    return musicd::io::ByteIoError::Io;
  }
}

// 未命中时的 tee 写流。source 懒打开；任意缓存失败都不影响客户端字节。
class CacheWriteStream final : public musicd::io::IByteReader,
                               public musicd::io::IStreamMetadata,
                               public musicd::io::ISeekableReader {
public:
  CacheWriteStream(std::shared_ptr<CacheObject> cache,
                   SourceFactory source_factory, std::string mime_type,
                   std::function<void()> release = {})
      : cache_(std::move(cache)), source_factory_(std::move(source_factory)),
        mime_(std::move(mime_type)), release_(std::move(release)) {}

  ~CacheWriteStream() override {
    if (cache_ && !cache_done_) {
      cache_->abort();
    }
    releaseGate();
  }

  musicd::io::StreamInfo info() const override {
    musicd::io::StreamInfo info;
    info.mime_type = mime_;
    if (!ensureSource().ok()) {
      return info;
    }
    if (auto *metadata = musicd::io::as_stream_metadata(source_.get())) {
      return metadata->info();
    }
    return info;
  }

  Status prepare() override {
    const Status status = ensureSource();
    if (!status.ok()) {
      return status;
    }
    auto *metadata = musicd::io::as_stream_metadata(source_.get());
    if (!metadata) {
      return Status::failure(
          Error::make(ErrorCode::Internal, "stream lacks metadata capability"));
    }
    auto prepared = metadata->prepare();
    if (prepared.ok()) {
      refreshContentLength();
    }
    return prepared;
  }

  Result<std::size_t, musicd::io::ByteIoError>
  read(musicd::io::ByteSpan buffer) override {
    if (cancelled_) {
      return Result<std::size_t, musicd::io::ByteIoError>::failure(
          musicd::io::ByteIoError::Aborted);
    }
    const Status status = ensureSource();
    if (!status.ok()) {
      return Result<std::size_t, musicd::io::ByteIoError>::failure(
          toByteError(status.error()));
    }
    if (buffer.empty()) {
      return Result<std::size_t, musicd::io::ByteIoError>::success(0);
    }

    started_ = true;
    auto chunk = source_->read(buffer);
    if (!chunk.ok()) {
      abortCache();
      return chunk;
    }
    if (chunk.value() == 0) {
      commitCache();
      return chunk;
    }

    if (cache_ && !cache_done_ && !bypassed_) {
      const Status wrote = cache_->write(buffer.data(), chunk.value());
      if (!wrote.ok()) {
        // 磁盘满/IO 错误：缓存放弃，但客户端字节继续流动。
        std::cerr << "[cache] tee write failed: " << wrote.error().message
                  << '\n';
        abortCache();
      }
    }

    bytes_written_ += static_cast<std::int64_t>(chunk.value());
    refreshContentLength();
    if (cache_ && !cache_done_ && !bypassed_ && content_length_ >= 0 &&
        bytes_written_ == content_length_) {
      commitCache();
    }
    return chunk;
  }

  Result<void, musicd::io::ByteIoError> seek(std::int64_t offset) override {
    auto forward = [this](std::int64_t target) {
      auto *seekable = musicd::io::as_seekable(source_.get());
      if (!seekable) {
        return Result<void, musicd::io::ByteIoError>::failure(
            musicd::io::ByteIoError::InvalidArgument);
      }
      return seekable->seek(target);
    };

    if (offset == 0 && !started_) {
      const Status status = ensureSource();
      if (!status.ok()) {
        return Result<void, musicd::io::ByteIoError>::failure(
            toByteError(status.error()));
      }
      return forward(0);
    }

    // 非零 seek 或读后 seek：缓存内容不再能代表客户端读到的字节。
    bypassed_ = true;
    abortCache();
    const Status status = ensureSource();
    if (!status.ok()) {
      return Result<void, musicd::io::ByteIoError>::failure(
          toByteError(status.error()));
    }
    return forward(offset);
  }

  void abort() noexcept override {
    cancelled_ = true;
    abortCache();
    if (source_) {
      source_->abort();
    }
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
    auto *metadata = musicd::io::as_stream_metadata(source_.get());
    if (!metadata) {
      return;
    }
    const musicd::io::StreamInfo info = metadata->info();
    if (info.size_bytes >= 0) {
      content_length_ = info.size_bytes;
    }
  }

  void commitCache() {
    if (!cache_ || cache_done_) {
      return;
    }
    cache_done_ = true;
    std::string etag;
    if (source_) {
      if (auto *metadata = musicd::io::as_stream_metadata(source_.get())) {
        etag = metadata->info().etag.value_or(std::string{});
      }
    }
    const Status status = cache_->commit(mime_, etag);
    if (!status.ok()) {
      // EOF/长度命中时 commit 失败只记日志；客户端已经收到全部字节。
      std::cerr << "[cache] tee commit failed: " << status.error().message
                << '\n';
      cache_->abort();
      cache_.reset();
    }
    releaseGate();
  }

  void abortCache() {
    if (cache_ && !cache_done_) {
      cache_->abort();
    }
    cache_.reset();
    cache_done_ = true;
    releaseGate();
  }

  void releaseGate() {
    if (release_) {
      std::function<void()> release = std::move(release_);
      release_ = nullptr;
      release();
    }
  }

  std::shared_ptr<CacheObject> cache_;
  SourceFactory source_factory_;
  std::string mime_;
  mutable std::unique_ptr<musicd::io::IByteReader> source_;
  mutable Error source_error_ =
      cacheError(ErrorCode::Internal, "no source");
  mutable bool source_failed_ = false;
  std::int64_t content_length_ = -1;
  std::int64_t bytes_written_ = 0;
  std::function<void()> release_;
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
  core_->startValidationWorkers();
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
  core_->stopValidationWorkers();
  core_->ready.store(false);
}

bool CacheLibrary::ready() const noexcept { return core_->ready.load(); }

bool CacheLibrary::enabled() const noexcept { return core_->options.enabled; }

const std::filesystem::path &CacheLibrary::database_path() const noexcept {
  return core_->database_path;
}

Result<std::shared_ptr<const CacheObject>>
CacheLibrary::match(const ImageCacheDescriptor &desc,
                    CacheValidator validator) {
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
    const std::optional<CacheDescriptorRow> descriptor =
        lookupDescriptor(database, key, type);
    if (!descriptor) {
      return Result<std::shared_ptr<const CacheObject>>::failure(
          cacheError(ErrorCode::NotFound, "cache entry not found"));
    }

    const std::optional<CacheFileRow> file =
        lookupFile(database, descriptor->content_sha256);
    if (!file) {
      // descriptor 指向的文件行不见了：清掉 descriptor，按 miss 处理。
      {
        std::lock_guard<std::mutex> lock(core_->write_mu);
        database.execute(
            "DELETE FROM cache_descriptors WHERE key=? AND type=?",
            {key, type});
      }
      return Result<std::shared_ptr<const CacheObject>>::failure(
          cacheError(ErrorCode::NotFound, "cache file is missing"));
    }

    const fs::path path = resolvePath(core_->options.directory, file->cache_file);
    std::error_code ec;
    if (!fs::is_regular_file(path, ec) || ec) {
      // 文件被外部删掉：文件行和所有指向它的 descriptor 一并清掉。
      {
        std::lock_guard<std::mutex> lock(core_->write_mu);
        database.execute(
            "DELETE FROM cache_descriptors WHERE content_sha256=?",
            {file->content_sha256});
        database.execute("DELETE FROM cache_files WHERE content_sha256=?",
                         {file->content_sha256});
      }
      return Result<std::shared_ptr<const CacheObject>>::failure(
          cacheError(ErrorCode::NotFound, "cache file is missing"));
    }

    const std::int64_t now = nowSeconds();
    {
      std::lock_guard<std::mutex> lock(core_->write_mu);
      database.execute(
          "UPDATE cache_files SET last_hit_at=? WHERE content_sha256=?",
          {now, file->content_sha256});
    }

    const auto state = core_->acquireState(*descriptor, *file, path);
    if (validator && !descriptor->invalid && !state->invalidated->load() &&
        nowMillis() - descriptor->validated_at >
            core_->options.revalidate_interval_ms) {
      core_->enqueueValidation(key, validator);
    }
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
                            Overwrite overwrite) {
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
    const std::optional<CacheDescriptorRow> descriptor =
        lookupDescriptor(database, key, type);
    if (descriptor && overwrite == Overwrite::No) {
      const std::optional<CacheFileRow> file =
          lookupFile(database, descriptor->content_sha256);
      bool exists = false;
      if (file) {
        const fs::path path =
            resolvePath(core_->options.directory, file->cache_file);
        std::error_code ec;
        exists = fs::is_regular_file(path, ec) && !ec;
      }
      if (exists) {
        return Result<std::shared_ptr<CacheObject>>::failure(
            cacheError(ErrorCode::Conflict, "cache entry already exists"));
      }
      // 悬空 descriptor 允许被新条目替换。
      std::lock_guard<std::mutex> lock(core_->write_mu);
      database.execute("DELETE FROM cache_descriptors WHERE key=? AND type=?",
                       {key, type});
    }

    std::shared_ptr<CacheObject> object =
        std::make_shared<CacheWriteObject>(core_, key, type);
    return Result<std::shared_ptr<CacheObject>>::success(std::move(object));
  } catch (const std::exception &ex) {
    return Result<std::shared_ptr<CacheObject>>::failure(
        cacheError(ErrorCode::Internal,
                   std::string("cache create failed: ") + ex.what()));
  }
}

Result<std::shared_ptr<CacheObject>>
CacheLibrary::create(const ImageCacheDescriptor &desc, Overwrite overwrite) {
  return create_writer(desc, overwrite);
}

Result<std::unique_ptr<musicd::io::IByteReader>>
CacheLibrary::open(const ImageCacheDescriptor &desc,
                   SourceFactory source_factory, std::string mime_type,
                   CacheValidator validator) {
  if (!core_->ready.load()) {
    return Result<std::unique_ptr<musicd::io::IByteReader>>::failure(
        cacheError(ErrorCode::Internal, "cache library is not initialized"));
  }
  if (!core_->options.enabled) {
    // 缓存关闭时直接回源，调用方行为与未接入缓存一致。
    if (!source_factory) {
      return Result<std::unique_ptr<musicd::io::IByteReader>>::failure(
          cacheError(ErrorCode::Internal, "no source factory"));
    }
    try {
      return source_factory();
    } catch (const std::exception &ex) {
      return Result<std::unique_ptr<musicd::io::IByteReader>>::failure(cacheError(
          ErrorCode::Internal,
          std::string("source factory failed: ") + ex.what()));
    }
  }

  // 命中直接读缓存；命中句柄在返回后由读流持有，写者不会在这里创建写对象。
  {
    auto matched = match(desc, validator);
    if (matched.ok()) {
      std::shared_ptr<const CacheObject> object = std::move(matched).value();
      if (!object->invalidated()) {
        return object->open_read();
      }
      // 失效条目：single-flight 回源覆盖；失败回落旧缓存字节。
      const std::string key = object->key();
      if (!source_factory || !core_->beginRefresh(key)) {
        return object->open_read();
      }
      Result<std::unique_ptr<musicd::io::IByteReader>> opened =
          Result<std::unique_ptr<musicd::io::IByteReader>>::failure(
              cacheError(ErrorCode::Internal, "no source factory"));
      try {
        opened = source_factory();
      } catch (const std::exception &ex) {
        opened = Result<std::unique_ptr<musicd::io::IByteReader>>::failure(cacheError(
            ErrorCode::Internal,
            std::string("source factory failed: ") + ex.what()));
      }
      if (!opened.ok() || !opened.value()) {
        core_->endRefresh(key);
        return object->open_read();
      }
      auto writer = create_writer(desc, Overwrite::Yes);
      if (!writer.ok()) {
        core_->endRefresh(key);
        return object->open_read();
      }
      // 放开旧句柄，否则 commit 会因 live reader 冲突而放弃覆盖。
      object.reset();
      auto pending = std::make_shared<std::unique_ptr<musicd::io::IByteReader>>(
          std::move(opened).value());
      SourceFactory once = [pending]() -> Result<std::unique_ptr<musicd::io::IByteReader>> {
        if (!*pending) {
          return Result<std::unique_ptr<musicd::io::IByteReader>>::failure(cacheError(
              ErrorCode::Internal, "source stream already consumed"));
        }
        return Result<std::unique_ptr<musicd::io::IByteReader>>::success(
            std::move(*pending));
      };
      auto release = [core = core_, key] { core->endRefresh(key); };
      std::unique_ptr<musicd::io::IByteReader> stream(
          new CacheWriteStream(std::move(writer).value(), std::move(once),
                               std::move(mime_type), std::move(release)));
      return Result<std::unique_ptr<musicd::io::IByteReader>>::success(std::move(stream));
    }
  }

  auto writer = create_writer(desc, Overwrite::Yes);
  if (!writer.ok()) {
    return Result<std::unique_ptr<musicd::io::IByteReader>>::failure(writer.error());
  }
  std::unique_ptr<musicd::io::IByteReader> stream(new CacheWriteStream(
      std::move(writer).value(), std::move(source_factory), std::move(mime_type)));
  return Result<std::unique_ptr<musicd::io::IByteReader>>::success(std::move(stream));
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

    // 按内容寻址的文件被任意多个 descriptor 共享，GC 一律以文件为粒度。
    // 删除顺序：先删所有 descriptor 行，再删文件行，最后删磁盘文件。
    auto evictFile = [&](const CacheFileRow &file) {
      const std::string stored = file.cache_file;
      if (core_->fileReferenced(stored)) {
        return;
      }
      std::lock_guard<std::mutex> lock(core_->write_mu);
      database.execute(
          "DELETE FROM cache_descriptors WHERE content_sha256=?",
          {file.content_sha256});
      database.execute("DELETE FROM cache_files WHERE content_sha256=?",
                       {file.content_sha256});
      removeOwnedFile(core_->options.directory, stored);
    };

    using FileList = std::vector<CacheFileRow>;
    auto listFiles = [&](const std::string &sql, const db::ParamList &params) {
      FileList files;
      const db::ResultSet result = database.query(sql, params);
      files.reserve(result.rows.size());
      for (const db::Row &row : result.rows) {
        CacheFileRow file;
        file.content_sha256 = textAt(row, 0);
        file.cache_file = textAt(row, 1);
        file.bytes = intAt(row, 2);
        file.last_hit_at = intAt(row, 3);
        files.push_back(std::move(file));
      }
      return files;
    };

    // 没有任何 descriptor 指向的文件：立即清理，不依赖 TTL 配置。
    for (const CacheFileRow &file :
         listFiles("SELECT f.content_sha256, f.cache_file, f.bytes, "
                   "f.last_hit_at FROM cache_files f "
                   "WHERE NOT EXISTS (SELECT 1 FROM cache_descriptors d "
                   "WHERE d.content_sha256 = f.content_sha256)",
                   {})) {
      evictFile(file);
    }

    if (core_->options.max_bytes > 0) {
      FileList files = listFiles(
          "SELECT content_sha256, cache_file, bytes, last_hit_at "
          "FROM cache_files ORDER BY last_hit_at ASC",
          {});
      std::uintmax_t total = 0;
      for (const CacheFileRow &file : files) {
        total += static_cast<std::uintmax_t>(file.bytes);
      }
      for (const CacheFileRow &file : files) {
        if (total <= core_->options.max_bytes) {
          break;
        }
        if (core_->fileReferenced(file.cache_file)) {
          continue;
        }
        evictFile(file);
        const std::uintmax_t bytes = static_cast<std::uintmax_t>(file.bytes);
        total = bytes >= total ? 0 : total - bytes;
      }
    }

    // 删除没有 DB 指针、也没有 live reader/pending writer 的旧版本文件。
    std::set<std::string> referenced;
    {
      const db::ResultSet result =
          database.query("SELECT cache_file FROM cache_files", {});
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
        "SELECT COUNT(*), COALESCE(SUM(bytes), 0) FROM cache_files");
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
