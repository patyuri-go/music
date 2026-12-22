#include "plugin/byte_io.h"

#include "io/byte_io.h"

#include <sol/sol.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <utility>
#include <vector>

namespace musicd::plugin {
namespace {

constexpr const char *kReaderMeta = "musicd.bytes.reader";
constexpr const char *kWriterMeta = "musicd.bytes.writer";
constexpr const char *kOpMeta = "musicd.bytes.op";
constexpr const char *kScopeMeta = "musicd.bytes.scope.meta";
constexpr const char *kScopeKey = "musicd.bytes.scope";
constexpr std::size_t kMaxReadBytes = 1024 * 1024;

int push_error(lua_State *L, const Error &error) {
  sol::state_view view(L);
  sol::table table = view.create_table(0, 3);
  table["code"] = std::string(error_code_name(error.code));
  table["message"] = error.message;
  table["retryable"] = error.retryable;
  sol::stack::push(L, sol::lua_nil);
  sol::stack::push(L, table);
  return 2;
}

int reject(lua_State *L, ErrorCode code, std::string message,
           bool retryable = false) {
  Error error = Error::make(code, std::move(message));
  error.retryable = retryable;
  return push_error(L, error);
}

template <typename T>
void push_shared_userdata(lua_State *L, const char *meta_key,
                          std::shared_ptr<T> value) {
  void *memory =
      lua_newuserdatauv(L, sizeof(std::shared_ptr<T>), 0);
  new (memory) std::shared_ptr<T>(std::move(value));
  lua_getfield(L, LUA_REGISTRYINDEX, meta_key);
  lua_setmetatable(L, -2);
}

template <typename T>
std::shared_ptr<T> userdata_shared(lua_State *L, int index,
                                   const char *meta_key) {
  void *memory = luaL_testudata(L, index, meta_key);
  if (memory == nullptr) {
    return nullptr;
  }
  return *static_cast<std::shared_ptr<T> *>(memory);
}

// ---------------------------------------------------------------------------
// 内存字节对象（同时是底层 C++ 对象，能力查询 dynamic_cast 可直接识别）

class MemoryByteReader final : public io::IByteReader,
                               public io::IStreamMetadata,
                               public io::ISeekableReader {
public:
  explicit MemoryByteReader(std::string data) : data_(std::move(data)) {}

  Result<std::size_t, io::ByteIoError> read(io::ByteSpan buffer) override {
    if (aborted_.load(std::memory_order_acquire)) {
      return Result<std::size_t, io::ByteIoError>::failure(
          io::ByteIoError::Aborted);
    }
    if (buffer.size() == 0 || offset_ >= data_.size()) {
      return Result<std::size_t, io::ByteIoError>::success(0);
    }
    const std::size_t remaining = data_.size() - offset_;
    const std::size_t count = std::min(buffer.size(), remaining);
    std::memcpy(buffer.data(), data_.data() + offset_, count);
    offset_ += count;
    return Result<std::size_t, io::ByteIoError>::success(count);
  }

  void abort() noexcept override {
    aborted_.store(true, std::memory_order_release);
  }

  io::StreamInfo info() const override {
    io::StreamInfo info;
    info.mime_type.clear();
    info.size_bytes = static_cast<std::int64_t>(data_.size());
    info.seekable = true;
    info.etag = std::nullopt;
    return info;
  }

  Status prepare() override {
    if (aborted_.load(std::memory_order_acquire)) {
      return Status::failure(io::to_error(io::ByteIoError::Aborted));
    }
    return Status::success();
  }

  Result<void, io::ByteIoError> seek(std::int64_t offset) override {
    if (offset < 0) {
      return Result<void, io::ByteIoError>::failure(
          io::ByteIoError::InvalidArgument);
    }
    if (aborted_.load(std::memory_order_acquire)) {
      return Result<void, io::ByteIoError>::failure(
          io::ByteIoError::Aborted);
    }
    offset_ = static_cast<std::size_t>(offset);
    return Result<void, io::ByteIoError>::success();
  }

private:
  std::string data_;
  std::size_t offset_ = 0;
  std::atomic<bool> aborted_{false};
};

class MemoryByteWriter final : public io::IByteWriter {
public:
  Result<std::size_t, io::ByteIoError>
  write(io::ConstByteSpan buffer) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (finished_) {
      return Result<std::size_t, io::ByteIoError>::failure(
          io::ByteIoError::Closed);
    }
    if (buffer.size() > 0) {
      data_.append(reinterpret_cast<const char *>(buffer.data()),
                   buffer.size());
    }
    return Result<std::size_t, io::ByteIoError>::success(buffer.size());
  }

  Result<void, io::ByteIoError> finish() override {
    std::lock_guard<std::mutex> lock(mutex_);
    finished_ = true;
    return Result<void, io::ByteIoError>::success();
  }

  std::string data() {
    std::lock_guard<std::mutex> lock(mutex_);
    return data_;
  }

private:
  std::mutex mutex_;
  std::string data_;
  bool finished_ = false;
};

// ---------------------------------------------------------------------------
// 句柄状态

class PendingByteOp;
struct ByteScope;

struct ReaderState : std::enable_shared_from_this<ReaderState> {
  std::shared_ptr<ByteScope> scope;
  std::shared_ptr<PluginExecutor> executor;
  ByteIoSubmit submit;
  ByteIoErrorMapper map_error;
  std::unique_ptr<io::IByteReader> reader;

  std::mutex mutex;
  std::shared_ptr<PendingByteOp> active;
  bool closed = false;
  bool transferred = false;
  bool failed = false;
  std::size_t in_flight = 0;
  bool has_snapshot = false;
  io::StreamInfo snapshot;
};

struct WriterState : std::enable_shared_from_this<WriterState> {
  std::shared_ptr<PluginExecutor> executor;
  ByteIoSubmit submit;
  std::unique_ptr<io::IByteWriter> writer;

  std::mutex mutex;
  std::shared_ptr<PendingByteOp> active;
  bool transferred = false;
  std::atomic<bool> finished{false};
};

struct ByteScope {
  std::shared_ptr<PluginExecutor> executor;
  std::mutex mutex;
  std::vector<std::weak_ptr<ReaderState>> readers;
};

// ---------------------------------------------------------------------------
// 异步字节操作

struct OpOutcome {
  bool ok = false;
  std::string data;
  std::size_t count = 0;
  Error error = Error::make(ErrorCode::Internal, "byte operation failed");
};

void clear_reader_active(const std::shared_ptr<ReaderState> &state,
                         const PendingByteOp *op,
                         bool failed = false) noexcept;
void clear_writer_active(const std::shared_ptr<WriterState> &state,
                         const PendingByteOp *op) noexcept;
void abort_reader_state(const std::shared_ptr<ReaderState> &state) noexcept;

class PendingByteOp final : public PluginAwaitable {
public:
  enum class Kind { Read, Write, Finish };

  PendingByteOp(Kind kind, std::shared_ptr<PluginExecutor> executor,
                std::weak_ptr<ReaderState> reader,
                std::weak_ptr<WriterState> writer, std::size_t max_bytes = 0,
                std::string write_data = {})
      : kind_(kind), executor_(std::move(executor)),
        reader_(std::move(reader)), writer_(std::move(writer)),
        max_bytes_(max_bytes), write_data_(std::move(write_data)) {}

  Kind kind() const noexcept { return kind_; }
  std::size_t max_bytes() const noexcept { return max_bytes_; }
  const std::string &write_data() const noexcept { return write_data_; }
  const std::shared_ptr<PluginExecutor> &executor() const noexcept {
    return executor_;
  }

  bool ready() const noexcept override {
    return ready_.load(std::memory_order_acquire);
  }

  int push_results(sol::state_view view) override {
    OpOutcome outcome;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      awaiting_.store(false, std::memory_order_release);
      outcome = outcome_;
    }
    lua_State *L = view.lua_state();
    if (!outcome.ok) {
      return push_error(L, outcome.error);
    }
    switch (kind_) {
    case Kind::Read:
      lua_pushlstring(L, outcome.data.data(), outcome.data.size());
      sol::stack::push(L, sol::lua_nil);
      return 2;
    case Kind::Write:
      lua_pushinteger(L, static_cast<lua_Integer>(outcome.count));
      sol::stack::push(L, sol::lua_nil);
      return 2;
    case Kind::Finish:
      lua_pushboolean(L, 1);
      sol::stack::push(L, sol::lua_nil);
      return 2;
    }
    return push_error(L, Error::make(ErrorCode::Internal, "未知字节操作"));
  }

  void cancel() noexcept override {
    if (ready()) {
      return;
    }
    if (kind_ == Kind::Read) {
      int expected = 0;
      exec_state_.compare_exchange_strong(expected, 2,
                                          std::memory_order_acq_rel);
      if (auto state = reader_.lock()) {
        abort_reader_state(state);
      }
      if (!ready()) {
        OpOutcome outcome;
        outcome.ok = false;
        outcome.error = io::to_error(io::ByteIoError::Aborted);
        finish_outcome(std::move(outcome));
      }
      return;
    }

    int expected = 0;
    if (exec_state_.compare_exchange_strong(expected, 2,
                                            std::memory_order_acq_rel)) {
      if (auto state = writer_.lock()) {
        clear_writer_active(state, this);
      }
      OpOutcome outcome;
      outcome.ok = false;
      outcome.error = io::to_error(io::ByteIoError::Aborted);
      finish_outcome(std::move(outcome));
      return;
    }
    if (exec_state_.load(std::memory_order_acquire) == 2 && !ready()) {
      OpOutcome outcome;
      outcome.ok = false;
      outcome.error = io::to_error(io::ByteIoError::Aborted);
      finish_outcome(std::move(outcome));
    }
  }

  bool mark_awaiting() noexcept {
    bool expected = false;
    return awaiting_.compare_exchange_strong(expected, true,
                                             std::memory_order_acq_rel);
  }

  void clear_awaiting() noexcept {
    awaiting_.store(false, std::memory_order_release);
  }

  bool mark_started() noexcept {
    int expected = 0;
    return exec_state_.compare_exchange_strong(expected, 1,
                                               std::memory_order_acq_rel);
  }

  void finish_outcome(OpOutcome outcome) noexcept {
    bool first = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!finished_) {
        finished_ = true;
        outcome_ = std::move(outcome);
        ready_.store(true, std::memory_order_release);
        first = true;
      }
    }
    if (first) {
      wake();
    }
  }

  void finish_cancelled() noexcept {
    if (ready()) {
      return;
    }
    int expected = 0;
    exec_state_.compare_exchange_strong(expected, 2,
                                        std::memory_order_acq_rel);
    OpOutcome outcome;
    outcome.ok = false;
    outcome.error = io::to_error(io::ByteIoError::Aborted);
    finish_outcome(std::move(outcome));
  }

private:
  void wake() noexcept {
    if (!executor_) {
      return;
    }
    try {
      executor_->post([] {});
    } catch (...) {
    }
  }

  Kind kind_;
  std::shared_ptr<PluginExecutor> executor_;
  std::weak_ptr<ReaderState> reader_;
  std::weak_ptr<WriterState> writer_;
  std::size_t max_bytes_ = 0;
  std::string write_data_;

  mutable std::mutex mutex_;
  std::atomic<bool> ready_{false};
  std::atomic<bool> awaiting_{false};
  std::atomic<int> exec_state_{0}; // 0=queued, 1=running, 2=cancelled
  bool finished_ = false;
  OpOutcome outcome_;
};

void clear_reader_active(const std::shared_ptr<ReaderState> &state,
                         const PendingByteOp *op, bool failed) noexcept {
  if (!state) {
    return;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->active && state->active.get() == op) {
    state->active.reset();
  }
  if (state->in_flight > 0) {
    --state->in_flight;
  }
  if (failed) {
    state->failed = true;
  }
}

void clear_writer_active(const std::shared_ptr<WriterState> &state,
                         const PendingByteOp *op) noexcept {
  if (!state) {
    return;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->active && state->active.get() == op) {
    state->active.reset();
  }
}

void abort_reader_state(const std::shared_ptr<ReaderState> &state) noexcept {
  if (!state) {
    return;
  }
  io::IByteReader *raw = nullptr;
  std::shared_ptr<PendingByteOp> active;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->transferred) {
      return;
    }
    if (!state->closed) {
      if (auto *meta = io::as_stream_metadata(state->reader.get())) {
        try {
          state->snapshot = meta->info();
          state->has_snapshot = true;
        } catch (...) {
        }
      }
      state->closed = true;
    }
    raw = state->reader.get();
    active = std::move(state->active);
    state->active.reset();
  }
  if (raw != nullptr) {
    try {
      raw->abort();
    } catch (...) {
    }
  }
  if (active) {
    active->finish_cancelled();
  }
}

// ---------------------------------------------------------------------------
// Lua 句柄元表方法

std::shared_ptr<ReaderState> reader_at(lua_State *L, int index) {
  return userdata_shared<ReaderState>(L, index, kReaderMeta);
}

std::shared_ptr<WriterState> writer_at(lua_State *L, int index) {
  return userdata_shared<WriterState>(L, index, kWriterMeta);
}

Error map_reader_error(const std::shared_ptr<ReaderState> &state,
                       Error error) {
  if (!state || !state->map_error) {
    return error;
  }
  try {
    return state->map_error(error);
  } catch (const std::exception &exc) {
    return Error::make(ErrorCode::Internal,
                       std::string("映射字节流错误失败: ") + exc.what());
  } catch (...) {
    return Error::make(ErrorCode::Internal, "映射字节流错误失败");
  }
}

int push_stream_info(lua_State *L, const io::StreamInfo &info) {
  sol::state_view view(L);
  sol::table table = view.create_table(0, 4);
  table["mime_type"] = info.mime_type;
  table["size_bytes"] = static_cast<lua_Integer>(info.size_bytes);
  table["seekable"] = info.seekable;
  if (info.etag.has_value()) {
    table["etag"] = *info.etag;
  } else {
    table["etag"] = sol::lua_nil;
  }
  sol::stack::push(L, table);
  return 1;
}

bool submit_op(const std::shared_ptr<PluginExecutor> &executor,
               const ByteIoSubmit &submit, std::function<void()> task) {
  if (executor) {
    try {
      // track 由调用方在操作成功建立后完成；此处只负责投递。
    } catch (...) {
      return false;
    }
  }
  if (!submit) {
    task();
    return true;
  }
  try {
    return submit(std::move(task));
  } catch (...) {
    return false;
  }
}

int lua_reader_read(lua_State *L) {
  auto state = reader_at(L, 1);
  if (!state) {
    return reject(L, ErrorCode::InvalidRequest, "无效的字节 reader");
  }
  if (!lua_isinteger(L, 2)) {
    return reject(L, ErrorCode::InvalidRequest,
                  "max_bytes 必须是 1..1048576 的整数");
  }
  const lua_Integer raw_count = lua_tointeger(L, 2);
  if (raw_count < 1 ||
      raw_count > static_cast<lua_Integer>(kMaxReadBytes)) {
    return reject(L, ErrorCode::InvalidRequest,
                  "max_bytes 必须是 1..1048576 的整数");
  }
  const std::size_t max_bytes = static_cast<std::size_t>(raw_count);

  std::shared_ptr<PendingByteOp> op;
  std::shared_ptr<PluginExecutor> executor;
  ByteIoSubmit submit;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->transferred) {
      return reject(L, ErrorCode::InvalidRequest, "字节句柄已转移给 C++");
    }
    if (state->closed) {
      return push_error(L, io::to_error(io::ByteIoError::Aborted));
    }
    if (state->active) {
      return reject(L, ErrorCode::Conflict, "字节 reader 已有未完成操作");
    }
    op = std::make_shared<PendingByteOp>(
        PendingByteOp::Kind::Read, state->executor, state,
        std::weak_ptr<WriterState>{}, max_bytes, std::string());
    state->active = op;
    ++state->in_flight;
    executor = state->executor;
    submit = state->submit;
  }

  auto task = [state, op]() {
    if (op->mark_started()) {
      OpOutcome outcome;
      bool failed = false;
      try {
        std::vector<std::byte> buffer(op->max_bytes());
        auto result = state->reader->read(
            io::ByteSpan(buffer.data(), buffer.size()));
        if (result.ok()) {
          const std::size_t got = result.value();
          outcome.ok = true;
          outcome.data.assign(
              reinterpret_cast<const char *>(buffer.data()), got);
        } else {
          outcome.error =
              map_reader_error(state, io::to_error(result.error()));
          failed = true;
        }
      } catch (const std::exception &error) {
        outcome.error =
            Error::make(ErrorCode::Internal, error.what());
        failed = true;
      } catch (...) {
        outcome.error =
            Error::make(ErrorCode::Internal, "字节读取异常");
        failed = true;
      }
      clear_reader_active(state, op.get(), failed);
      op->finish_outcome(std::move(outcome));
    } else {
      clear_reader_active(state, op.get(), false);
      op->finish_cancelled();
    }
  };

  if (!submit_op(executor, submit, std::move(task))) {
    clear_reader_active(state, op.get(), false);
    Error limited =
        Error::make(ErrorCode::RateLimited, "未完成的字节操作过多");
    limited.retryable = true;
    return push_error(L, map_reader_error(state, std::move(limited)));
  }
  if (executor) {
    executor->track(op);
  }
  push_shared_userdata(L, kOpMeta, std::move(op));
  return 1;
}

int lua_reader_close(lua_State *L) {
  auto state = reader_at(L, 1);
  if (!state) {
    return reject(L, ErrorCode::InvalidRequest, "无效的字节 reader");
  }
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->transferred) {
      return reject(L, ErrorCode::InvalidRequest, "字节句柄已转移给 C++");
    }
  }
  abort_reader_state(state);
  lua_pushboolean(L, 1);
  return 1;
}

int lua_reader_info(lua_State *L) {
  auto state = reader_at(L, 1);
  if (!state) {
    return reject(L, ErrorCode::InvalidRequest, "无效的字节 reader");
  }
  bool closed = false;
  bool has_snapshot = false;
  io::StreamInfo snapshot;
  io::IStreamMetadata *meta = nullptr;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->transferred) {
      return reject(L, ErrorCode::InvalidRequest, "字节句柄已转移给 C++");
    }
    closed = state->closed;
    has_snapshot = state->has_snapshot;
    snapshot = state->snapshot;
    if (!closed) {
      meta = io::as_stream_metadata(state->reader.get());
      if (meta == nullptr) {
        return reject(L, ErrorCode::Unsupported,
                      "该字节 reader 不支持元数据");
      }
    }
  }
  if (closed) {
    if (has_snapshot) {
      return push_stream_info(L, snapshot);
    }
    return push_error(L, io::to_error(io::ByteIoError::Aborted));
  }
  try {
    return push_stream_info(L, meta->info());
  } catch (const std::exception &error) {
    return reject(L, ErrorCode::Internal, error.what());
  } catch (...) {
    return reject(L, ErrorCode::Internal, "读取元数据异常");
  }
}

int lua_reader_prepare(lua_State *L) {
  auto state = reader_at(L, 1);
  if (!state) {
    return reject(L, ErrorCode::InvalidRequest, "无效的字节 reader");
  }
  io::IStreamMetadata *meta = nullptr;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->transferred) {
      return reject(L, ErrorCode::InvalidRequest, "字节句柄已转移给 C++");
    }
    if (state->closed) {
      return push_error(L, io::to_error(io::ByteIoError::Aborted));
    }
    if (state->active) {
      return reject(L, ErrorCode::Conflict, "字节 reader 已有未完成操作");
    }
    meta = io::as_stream_metadata(state->reader.get());
    if (meta == nullptr) {
      return reject(L, ErrorCode::Unsupported,
                    "该字节 reader 不支持元数据");
    }
  }
  try {
    Status status = meta->prepare();
    if (status.ok()) {
      lua_pushboolean(L, 1);
      return 1;
    }
    return push_error(L, map_reader_error(state, status.error()));
  } catch (const std::exception &error) {
    return reject(L, ErrorCode::Internal, error.what());
  } catch (...) {
    return reject(L, ErrorCode::Internal, "准备元数据异常");
  }
}

int lua_reader_seek(lua_State *L) {
  auto state = reader_at(L, 1);
  if (!state) {
    return reject(L, ErrorCode::InvalidRequest, "无效的字节 reader");
  }
  if (!lua_isinteger(L, 2)) {
    return reject(L, ErrorCode::InvalidRequest,
                  "offset 必须是非负整数");
  }
  const lua_Integer raw_offset = lua_tointeger(L, 2);
  if (raw_offset < 0) {
    return reject(L, ErrorCode::InvalidRequest,
                  "offset 必须是非负整数");
  }
  io::ISeekableReader *seekable = nullptr;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->transferred) {
      return reject(L, ErrorCode::InvalidRequest, "字节句柄已转移给 C++");
    }
    if (state->closed) {
      return push_error(L, io::to_error(io::ByteIoError::Aborted));
    }
    if (state->active) {
      return reject(L, ErrorCode::Conflict, "字节 reader 已有未完成操作");
    }
    seekable = io::as_seekable(state->reader.get());
    if (seekable == nullptr) {
      return reject(L, ErrorCode::Unsupported,
                    "该字节 reader 不支持 seek");
    }
  }
  try {
    auto result = seekable->seek(static_cast<std::int64_t>(raw_offset));
    if (result.ok()) {
      lua_pushboolean(L, 1);
      return 1;
    }
    return push_error(L, map_reader_error(state, io::to_error(result.error())));
  } catch (const std::exception &error) {
    return reject(L, ErrorCode::Internal, error.what());
  } catch (...) {
    return reject(L, ErrorCode::Internal, "字节 seek 异常");
  }
}

int lua_reader_gc(lua_State *L) {
  auto *slot =
      static_cast<std::shared_ptr<ReaderState> *>(
          luaL_testudata(L, 1, kReaderMeta));
  if (slot != nullptr) {
    if (*slot) {
      try {
        abort_reader_state(*slot);
      } catch (...) {
      }
    }
    std::destroy_at(slot);
  }
  return 0;
}

int lua_writer_write(lua_State *L) {
  auto state = writer_at(L, 1);
  if (!state) {
    return reject(L, ErrorCode::InvalidRequest, "无效的字节 writer");
  }
  if (lua_type(L, 2) != LUA_TSTRING) {
    return reject(L, ErrorCode::InvalidRequest, "write 参数必须是字符串");
  }
  std::size_t size = 0;
  const char *data = lua_tolstring(L, 2, &size);
  std::string bytes(data, size);

  std::shared_ptr<PendingByteOp> op;
  std::shared_ptr<PluginExecutor> executor;
  ByteIoSubmit submit;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->transferred) {
      return reject(L, ErrorCode::InvalidRequest, "字节句柄已转移给 C++");
    }
    if (state->finished.load(std::memory_order_acquire)) {
      return push_error(L, io::to_error(io::ByteIoError::Closed));
    }
    if (state->active) {
      return reject(L, ErrorCode::Conflict, "字节 writer 已有未完成操作");
    }
    op = std::make_shared<PendingByteOp>(
        PendingByteOp::Kind::Write, state->executor,
        std::weak_ptr<ReaderState>{}, state, 0, std::move(bytes));
    state->active = op;
    executor = state->executor;
    submit = state->submit;
  }

  auto task = [state, op]() {
    if (op->mark_started()) {
      OpOutcome outcome;
      try {
        const std::string &data = op->write_data();
        auto result = state->writer->write(io::ConstByteSpan(
            reinterpret_cast<const std::byte *>(data.data()), data.size()));
        if (result.ok()) {
          outcome.ok = true;
          outcome.count = result.value();
        } else {
          outcome.error = io::to_error(result.error());
        }
      } catch (const std::exception &error) {
        outcome.error = Error::make(ErrorCode::Internal, error.what());
      } catch (...) {
        outcome.error = Error::make(ErrorCode::Internal, "字节写入异常");
      }
      clear_writer_active(state, op.get());
      op->finish_outcome(std::move(outcome));
    } else {
      clear_writer_active(state, op.get());
      op->finish_cancelled();
    }
  };

  if (!submit_op(executor, submit, std::move(task))) {
    clear_writer_active(state, op.get());
    return reject(L, ErrorCode::RateLimited, "未完成的字节操作过多", true);
  }
  if (executor) {
    executor->track(op);
  }
  push_shared_userdata(L, kOpMeta, std::move(op));
  return 1;
}

int lua_writer_finish(lua_State *L) {
  auto state = writer_at(L, 1);
  if (!state) {
    return reject(L, ErrorCode::InvalidRequest, "无效的字节 writer");
  }
  std::shared_ptr<PendingByteOp> op;
  std::shared_ptr<PluginExecutor> executor;
  ByteIoSubmit submit;
  bool already_finished = false;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->transferred) {
      return reject(L, ErrorCode::InvalidRequest, "字节句柄已转移给 C++");
    }
    if (state->active) {
      return reject(L, ErrorCode::Conflict, "字节 writer 已有未完成操作");
    }
    if (state->finished.load(std::memory_order_acquire)) {
      already_finished = true;
      op = std::make_shared<PendingByteOp>(
          PendingByteOp::Kind::Finish, state->executor,
          std::weak_ptr<ReaderState>{}, state);
    } else {
      op = std::make_shared<PendingByteOp>(
          PendingByteOp::Kind::Finish, state->executor,
          std::weak_ptr<ReaderState>{}, state);
      state->active = op;
      executor = state->executor;
      submit = state->submit;
    }
  }

  if (already_finished) {
    OpOutcome outcome;
    outcome.ok = true;
    op->finish_outcome(std::move(outcome));
    push_shared_userdata(L, kOpMeta, std::move(op));
    return 1;
  }

  auto task = [state, op]() {
    if (op->mark_started()) {
      OpOutcome outcome;
      try {
        auto result = state->writer->finish();
        if (result.ok()) {
          state->finished.store(true, std::memory_order_release);
          outcome.ok = true;
        } else {
          outcome.error = io::to_error(result.error());
        }
      } catch (const std::exception &error) {
        outcome.error = Error::make(ErrorCode::Internal, error.what());
      } catch (...) {
        outcome.error = Error::make(ErrorCode::Internal, "字节 finish 异常");
      }
      clear_writer_active(state, op.get());
      op->finish_outcome(std::move(outcome));
    } else {
      clear_writer_active(state, op.get());
      op->finish_cancelled();
    }
  };

  if (!submit_op(executor, submit, std::move(task))) {
    clear_writer_active(state, op.get());
    return reject(L, ErrorCode::RateLimited, "未完成的字节操作过多", true);
  }
  if (executor) {
    executor->track(op);
  }
  push_shared_userdata(L, kOpMeta, std::move(op));
  return 1;
}

int lua_memory_writer_data(lua_State *L) {
  auto state = userdata_shared<WriterState>(L, 1, kWriterMeta);
  if (!state) {
    return reject(L, ErrorCode::InvalidRequest, "无效的字节 writer");
  }
  std::string data;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->transferred) {
      return reject(L, ErrorCode::InvalidRequest, "字节句柄已转移给 C++");
    }
    auto *memory = dynamic_cast<MemoryByteWriter *>(state->writer.get());
    if (memory == nullptr) {
      return reject(L, ErrorCode::Unsupported,
                    "该 writer 不支持读取内存数据");
    }
    data = memory->data();
  }
  lua_pushlstring(L, data.data(), data.size());
  return 1;
}

int lua_writer_gc(lua_State *L) {
  auto *slot = static_cast<std::shared_ptr<WriterState> *>(
      luaL_testudata(L, 1, kWriterMeta));
  if (slot != nullptr) {
    if (*slot) {
      std::shared_ptr<PendingByteOp> active;
      {
        std::lock_guard<std::mutex> lock((*slot)->mutex);
        active = (*slot)->active;
      }
      if (active) {
        active->cancel();
      }
    }
    std::destroy_at(slot);
  }
  return 0;
}

int lua_op_await(lua_State *L) {
  auto *slot = static_cast<std::shared_ptr<PendingByteOp> *>(
      luaL_testudata(L, 1, kOpMeta));
  if (slot == nullptr || !*slot) {
    return reject(L, ErrorCode::Internal, "无效的字节操作句柄");
  }
  PendingByteOp *op = slot->get();
  if (!op->mark_awaiting()) {
    return reject(L, ErrorCode::InvalidRequest, "该操作已在等待中");
  }
  int count = 0;
  if (PluginExecutor *executor = op->executor().get()) {
    count = executor->await(*slot);
  }
  if (count == 0 && op->ready()) {
    count = op->push_results(sol::state_view(L));
  }
  op->clear_awaiting();
  if (count == 0) {
    return reject(L, ErrorCode::Internal, "无法等待字节操作");
  }
  return count;
}

int lua_op_cancel(lua_State *L) {
  auto *slot = static_cast<std::shared_ptr<PendingByteOp> *>(
      luaL_testudata(L, 1, kOpMeta));
  if (slot != nullptr && *slot) {
    (*slot)->cancel();
  }
  return 0;
}

int lua_op_gc(lua_State *L) {
  auto *slot = static_cast<std::shared_ptr<PendingByteOp> *>(
      luaL_testudata(L, 1, kOpMeta));
  if (slot != nullptr) {
    if (*slot) {
      try {
        (*slot)->cancel();
      } catch (...) {
      }
    }
    std::destroy_at(slot);
  }
  return 0;
}

int lua_scope_gc(lua_State *L) {
  auto *slot = static_cast<std::shared_ptr<ByteScope> *>(
      luaL_testudata(L, 1, kScopeMeta));
  if (slot != nullptr) {
    std::destroy_at(slot);
  }
  return 0;
}

// ---------------------------------------------------------------------------
// 元表注册与 scope

bool registry_has_table(lua_State *L, const char *key) {
  lua_getfield(L, LUA_REGISTRYINDEX, key);
  const bool exists = lua_istable(L, -1);
  lua_pop(L, 1);
  return exists;
}

void set_raw_method(lua_State *L, const char *name, lua_CFunction fn) {
  lua_pushcfunction(L, fn);
  lua_setfield(L, -2, name);
}

void register_meta(lua_State *L, const char *key, bool (*setup)(lua_State *)) {
  if (registry_has_table(L, key)) {
    return;
  }
  lua_newtable(L);
  setup(L);
  lua_pushvalue(L, -1);
  lua_setfield(L, -2, "__index");
  lua_pushstring(L, key);
  lua_setfield(L, -2, "__metatable");
  lua_pushvalue(L, -1);
  lua_setfield(L, LUA_REGISTRYINDEX, key);
  lua_pop(L, 1);
}

bool setup_reader_meta(lua_State *L) {
  set_raw_method(L, "read", &lua_reader_read);
  set_raw_method(L, "close", &lua_reader_close);
  set_raw_method(L, "info", &lua_reader_info);
  set_raw_method(L, "prepare", &lua_reader_prepare);
  set_raw_method(L, "seek", &lua_reader_seek);
  set_raw_method(L, "__gc", &lua_reader_gc);
  return true;
}

bool setup_writer_meta(lua_State *L) {
  set_raw_method(L, "write", &lua_writer_write);
  set_raw_method(L, "finish", &lua_writer_finish);
  set_raw_method(L, "data", &lua_memory_writer_data);
  set_raw_method(L, "__gc", &lua_writer_gc);
  return true;
}

bool setup_op_meta(lua_State *L) {
  set_raw_method(L, "await", &lua_op_await);
  set_raw_method(L, "cancel", &lua_op_cancel);
  set_raw_method(L, "__gc", &lua_op_gc);
  return true;
}

bool setup_scope_meta(lua_State *L) {
  set_raw_method(L, "__gc", &lua_scope_gc);
  return true;
}

void ensure_metatables(sol::state_view view) {
  lua_State *L = view.lua_state();
  register_meta(L, kReaderMeta, &setup_reader_meta);
  register_meta(L, kWriterMeta, &setup_writer_meta);
  register_meta(L, kOpMeta, &setup_op_meta);
  register_meta(L, kScopeMeta, &setup_scope_meta);
}

std::shared_ptr<ByteScope> get_scope(lua_State *L) {
  lua_getfield(L, LUA_REGISTRYINDEX, kScopeKey);
  auto *slot = static_cast<std::shared_ptr<ByteScope> *>(
      luaL_testudata(L, -1, kScopeMeta));
  std::shared_ptr<ByteScope> scope;
  if (slot != nullptr && *slot) {
    scope = *slot;
  }
  lua_pop(L, 1);
  return scope;
}

std::shared_ptr<ByteScope>
get_or_create_scope(sol::state_view view,
                    const std::shared_ptr<PluginExecutor> &executor) {
  ensure_metatables(view);
  lua_State *L = view.lua_state();
  auto scope = get_scope(L);
  bool created = false;
  if (!scope) {
    scope = std::make_shared<ByteScope>();
    created = true;
  }
  if (executor) {
    scope->executor = executor;
  }
  if (created) {
    push_shared_userdata(L, kScopeMeta, scope);
    lua_setfield(L, LUA_REGISTRYINDEX, kScopeKey);
  }
  return scope;
}

void track_reader(const std::shared_ptr<ByteScope> &scope,
                  const std::shared_ptr<ReaderState> &state) {
  if (!scope) {
    return;
  }
  std::lock_guard<std::mutex> lock(scope->mutex);
  auto &readers = scope->readers;
  readers.erase(
      std::remove_if(readers.begin(), readers.end(),
                     [](const std::weak_ptr<ReaderState> &weak) {
                       return weak.expired();
                     }),
      readers.end());
  readers.push_back(state);
}

int lua_bytes_reader(lua_State *L) {
  std::string data;
  if (lua_gettop(L) >= 1 && !lua_isnil(L, 1)) {
    if (lua_type(L, 1) != LUA_TSTRING) {
      return reject(L, ErrorCode::InvalidRequest,
                    "bytes.reader 参数必须是字符串");
    }
    std::size_t length = 0;
    const char *bytes = lua_tolstring(L, 1, &length);
    data.assign(bytes, length);
  }
  auto scope = get_scope(L);
  if (!scope || !scope->executor) {
    return reject(L, ErrorCode::Internal, "字节 IO 未初始化");
  }
  auto reader = std::make_unique<MemoryByteReader>(std::move(data));
  sol::object handle = wrap_byte_reader(
      sol::state_view(L), scope->executor, std::move(reader), {});
  sol::stack::push(L, handle);
  return 1;
}

int lua_bytes_writer(lua_State *L) {
  auto scope = get_scope(L);
  if (!scope || !scope->executor) {
    return reject(L, ErrorCode::Internal, "字节 IO 未初始化");
  }
  auto writer = std::make_unique<MemoryByteWriter>();
  sol::object handle = wrap_byte_writer(
      sol::state_view(L), scope->executor, std::move(writer), {});
  sol::stack::push(L, handle);
  return 1;
}

} // namespace

// ---------------------------------------------------------------------------
// 公共 API

sol::object wrap_byte_reader(sol::state_view view,
                             std::shared_ptr<PluginExecutor> executor,
                             std::unique_ptr<io::IByteReader> reader,
                             ByteIoSubmit submit,
                             ByteIoErrorMapper map_error) {
  ensure_metatables(view);
  auto scope = get_or_create_scope(view, executor);
  auto state = std::make_shared<ReaderState>();
  state->scope = scope;
  state->executor = std::move(executor);
  state->submit = std::move(submit);
  state->map_error = std::move(map_error);
  state->reader = std::move(reader);
  track_reader(scope, state);

  lua_State *L = view.lua_state();
  push_shared_userdata(L, kReaderMeta, std::move(state));
  return sol::stack::pop<sol::object>(L);
}

sol::object wrap_byte_writer(sol::state_view view,
                             std::shared_ptr<PluginExecutor> executor,
                             std::unique_ptr<io::IByteWriter> writer,
                             ByteIoSubmit submit) {
  ensure_metatables(view);
  auto state = std::make_shared<WriterState>();
  state->executor = std::move(executor);
  state->submit = std::move(submit);
  state->writer = std::move(writer);

  lua_State *L = view.lua_state();
  push_shared_userdata(L, kWriterMeta, std::move(state));
  return sol::stack::pop<sol::object>(L);
}

Result<std::unique_ptr<io::IByteReader>>
take_byte_reader(const sol::object &handle) {
  if (!handle.valid() || handle.get_type() != sol::type::userdata) {
    return Result<std::unique_ptr<io::IByteReader>>::failure(
        Error::make(ErrorCode::InvalidRequest, "不是字节 reader 句柄"));
  }
  lua_State *L = handle.lua_state();
  sol::stack::push(L, handle);
  void *memory = luaL_testudata(L, -1, kReaderMeta);
  if (memory == nullptr) {
    lua_pop(L, 1);
    return Result<std::unique_ptr<io::IByteReader>>::failure(
        Error::make(ErrorCode::InvalidRequest, "不是字节 reader 句柄"));
  }
  auto state =
      *static_cast<std::shared_ptr<ReaderState> *>(memory);
  lua_pop(L, 1);
  if (!state) {
    return Result<std::unique_ptr<io::IByteReader>>::failure(
        Error::make(ErrorCode::InvalidRequest, "无效的字节 reader 句柄"));
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->transferred) {
    return Result<std::unique_ptr<io::IByteReader>>::failure(
        Error::make(ErrorCode::InvalidRequest, "字节句柄已转移给 C++"));
  }
  if (state->closed) {
    return Result<std::unique_ptr<io::IByteReader>>::failure(
        Error::make(ErrorCode::InvalidRequest, "字节 reader 已关闭"));
  }
  if (state->failed) {
    return Result<std::unique_ptr<io::IByteReader>>::failure(
        Error::make(ErrorCode::InvalidRequest, "字节 reader 已失败"));
  }
  if (state->active || state->in_flight > 0) {
    return Result<std::unique_ptr<io::IByteReader>>::failure(
        Error::make(ErrorCode::Conflict, "字节 reader 仍有未完成操作"));
  }
  if (!state->reader) {
    return Result<std::unique_ptr<io::IByteReader>>::failure(
        Error::make(ErrorCode::InvalidRequest, "字节 reader 已失效"));
  }
  state->transferred = true;
  return Result<std::unique_ptr<io::IByteReader>>::success(
      std::move(state->reader));
}

Result<std::unique_ptr<io::IByteReader>>
take_scannable_byte_reader(const sol::object &handle) {
  if (!handle.valid() || handle.get_type() != sol::type::userdata) {
    return Result<std::unique_ptr<io::IByteReader>>::failure(
        Error::make(ErrorCode::InvalidRequest, "不是字节 reader 句柄"));
  }
  lua_State *L = handle.lua_state();
  sol::stack::push(L, handle);
  void *memory = luaL_testudata(L, -1, kReaderMeta);
  if (memory == nullptr) {
    lua_pop(L, 1);
    return Result<std::unique_ptr<io::IByteReader>>::failure(
        Error::make(ErrorCode::InvalidRequest, "不是字节 reader 句柄"));
  }
  auto state = *static_cast<std::shared_ptr<ReaderState> *>(memory);
  lua_pop(L, 1);
  if (!state) {
    return Result<std::unique_ptr<io::IByteReader>>::failure(
        Error::make(ErrorCode::InvalidRequest, "无效的字节 reader 句柄"));
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->transferred) {
    return Result<std::unique_ptr<io::IByteReader>>::failure(
        Error::make(ErrorCode::InvalidRequest, "字节句柄已转移给 C++"));
  }
  if (state->closed) {
    return Result<std::unique_ptr<io::IByteReader>>::failure(
        Error::make(ErrorCode::InvalidRequest, "字节 reader 已关闭"));
  }
  if (state->failed) {
    return Result<std::unique_ptr<io::IByteReader>>::failure(
        Error::make(ErrorCode::InvalidRequest, "字节 reader 已失败"));
  }
  if (state->active || state->in_flight > 0) {
    return Result<std::unique_ptr<io::IByteReader>>::failure(
        Error::make(ErrorCode::Conflict, "字节 reader 仍有未完成操作"));
  }
  if (!state->reader) {
    return Result<std::unique_ptr<io::IByteReader>>::failure(
        Error::make(ErrorCode::InvalidRequest, "字节 reader 已失效"));
  }
  if (io::as_stream_metadata(state->reader.get()) == nullptr ||
      io::as_seekable(state->reader.get()) == nullptr) {
    return Result<std::unique_ptr<io::IByteReader>>::failure(
        Error::make(ErrorCode::Unsupported,
                    "字节流不支持元数据扫描所需的 seek/长度能力"));
  }
  try {
    const io::StreamInfo info =
        io::as_stream_metadata(state->reader.get())->info();
    if (!info.seekable) {
      return Result<std::unique_ptr<io::IByteReader>>::failure(
          Error::make(ErrorCode::Unsupported, "字节流不可 seek"));
    }
  } catch (const std::exception &error) {
    return Result<std::unique_ptr<io::IByteReader>>::failure(
        Error::make(ErrorCode::Internal,
                    std::string("读取字节流元信息失败: ") + error.what()));
  } catch (...) {
    return Result<std::unique_ptr<io::IByteReader>>::failure(
        Error::make(ErrorCode::Internal, "读取字节流元信息失败"));
  }
  state->transferred = true;
  return Result<std::unique_ptr<io::IByteReader>>::success(
      std::move(state->reader));
}

Result<std::unique_ptr<io::IByteWriter>>
take_byte_writer(const sol::object &handle) {
  if (!handle.valid() || handle.get_type() != sol::type::userdata) {
    return Result<std::unique_ptr<io::IByteWriter>>::failure(
        Error::make(ErrorCode::InvalidRequest, "不是字节 writer 句柄"));
  }
  lua_State *L = handle.lua_state();
  sol::stack::push(L, handle);
  auto *slot = static_cast<std::shared_ptr<WriterState> *>(
      luaL_testudata(L, -1, kWriterMeta));
  if (slot == nullptr) {
    lua_pop(L, 1);
    return Result<std::unique_ptr<io::IByteWriter>>::failure(
        Error::make(ErrorCode::InvalidRequest, "不是字节 writer 句柄"));
  }
  auto state = *slot;
  lua_pop(L, 1);
  if (!state) {
    return Result<std::unique_ptr<io::IByteWriter>>::failure(
        Error::make(ErrorCode::InvalidRequest, "无效的字节 writer 句柄"));
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->transferred) {
    return Result<std::unique_ptr<io::IByteWriter>>::failure(
        Error::make(ErrorCode::InvalidRequest, "字节句柄已转移给 C++"));
  }
  if (state->active) {
    return Result<std::unique_ptr<io::IByteWriter>>::failure(
        Error::make(ErrorCode::Conflict, "字节 writer 仍有未完成操作"));
  }
  if (!state->writer) {
    return Result<std::unique_ptr<io::IByteWriter>>::failure(
        Error::make(ErrorCode::InvalidRequest, "字节 writer 已失效"));
  }
  state->transferred = true;
  return Result<std::unique_ptr<io::IByteWriter>>::success(
      std::move(state->writer));
}

void inject_byte_io(sol::state_view view,
                    std::shared_ptr<PluginExecutor> executor,
                    sol::table host) {
  get_or_create_scope(view, executor);
  sol::table bytes = view.create_table();
  lua_State *L = view.lua_state();
  sol::stack::push(L, bytes);
  lua_pushcfunction(L, &lua_bytes_reader);
  lua_setfield(L, -2, "reader");
  lua_pushcfunction(L, &lua_bytes_writer);
  lua_setfield(L, -2, "writer");
  lua_pop(L, 1);
  host["bytes"] = bytes;
}

void cleanup_byte_io(sol::state_view view) noexcept {
  try {
    lua_State *L = view.lua_state();
    if (L == nullptr) {
      return;
    }
    auto scope = get_scope(L);
    if (!scope) {
      return;
    }
    std::vector<std::shared_ptr<ReaderState>> live;
    {
      std::lock_guard<std::mutex> lock(scope->mutex);
      for (const auto &weak : scope->readers) {
        if (auto reader = weak.lock()) {
          live.push_back(std::move(reader));
        }
      }
      scope->readers.clear();
    }
    for (const auto &reader : live) {
      abort_reader_state(reader);
    }
  } catch (...) {
  }
}

} // namespace musicd::plugin
