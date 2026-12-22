// 存储读取流与流式元数据扫描模块测试的共享测试设施。
//
// 提供临时插件树、Lua 检查/驱动模块、可注入等待与错误的字节 reader、
// FakeStorage 以及加载真实 PluginHost 的辅助函数。

#ifndef MUSICD_TEST_PLUGIN_STORAGE_METADATA_TEST_SUPPORT_H
#define MUSICD_TEST_PLUGIN_STORAGE_METADATA_TEST_SUPPORT_H

#include "io/byte_io.h"
#include "plugin/byte_io.h"
#include "plugin/plugin_host.h"
#include "storage/storage_reader.h"

#include <gtest/gtest.h>
#include <sol/sol.hpp>

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace plugin_storage_metadata_test {

namespace fs = std::filesystem;

using musicd::Error;
using musicd::ErrorCode;
using musicd::Status;
using musicd::io::ByteIoError;
using musicd::io::IByteReader;
using musicd::io::ISeekableReader;
using musicd::io::IStreamMetadata;
using musicd::io::StreamInfo;
using musicd::plugin::LuaCallStatus;
using musicd::plugin::PluginExecutor;
using musicd::plugin::PluginHost;
using musicd::plugin::PluginHostModule;
using musicd::plugin::PluginHostOptions;
using musicd::plugin::PluginModuleContext;
using musicd::plugin::wrap_byte_reader;
using storage::IStorageReader;
using storage::OpenOptions;

// ---------------------------------------------------------------------------
// 临时插件树与通用测试设施

class TempTree {
public:
  TempTree() {
    static std::atomic<int> counter{0};
    path_ = fs::temp_directory_path() /
            ("musicd_storage_metadata_test_" + std::to_string(::getpid()) +
             "_" + std::to_string(counter.fetch_add(1)));
    std::error_code ec;
    fs::remove_all(path_, ec);
    fs::create_directories(path_, ec);
  }

  ~TempTree() {
    std::error_code ec;
    fs::remove_all(path_, ec);
  }

  TempTree(const TempTree &) = delete;
  TempTree &operator=(const TempTree &) = delete;

  const fs::path &path() const { return path_; }

  void write(const fs::path &relative, const std::string &content) const {
    const fs::path target = path_ / relative;
    std::error_code ec;
    fs::create_directories(target.parent_path(), ec);
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.close();
    if (!out) {
      throw std::runtime_error("无法写入测试文件: " + target.string());
    }
  }

  void add_plugin(const std::string &directory, const std::string &id,
                  const std::string &body) const {
    write(fs::path(directory) / "manifest.json",
          R"({"id": ")" + id + R"(", "entry": "main.lua"})");
    write(fs::path(directory) / "main.lua",
          "function setup(host, settings)\n" + body + "\nend\n");
  }

  void add_source(const std::string &directory, const std::string &id,
                  const std::string &source) const {
    write(fs::path(directory) / "manifest.json",
          R"({"id": ")" + id + R"(", "entry": "main.lua"})");
    write(fs::path(directory) / "main.lua", source);
  }

private:
  fs::path path_;
};

inline PluginHostOptions options_for(
    const TempTree &tree,
    std::vector<std::shared_ptr<PluginHostModule>> modules = {}) {
  PluginHostOptions options;
  options.plugins_dir = tree.path();
  options.modules = std::move(modules);
  return options;
}

inline void expect_load_ok(PluginHost &host) {
  auto loaded = host.load_all();
  ASSERT_TRUE(loaded.ok()) << (loaded.ok() ? "" : loaded.error().message);
  ASSERT_TRUE(loaded.value().errors.empty())
      << (loaded.value().errors.empty() ? "" : loaded.value().errors.front());
}

inline std::string fixture_bytes(const std::string &name) {
  const fs::path path = fs::path(MUSICD_TEST_AUDIO_FIXTURES) / name;
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    throw std::runtime_error("无法读取测试音频: " + path.string());
  }
  std::ostringstream buffer;
  buffer << in.rdbuf();
  return buffer.str();
}

class InspectModule final : public PluginHostModule {
public:
  Status install(const PluginModuleContext &) override {
    return Status::success();
  }
  Status commit(const PluginModuleContext &) override {
    return Status::success();
  }
  void discard(const PluginModuleContext &ctx) noexcept override {
    std::string value = "<none>";
    if (ctx.lua.lua_state() != nullptr) {
      const sol::object status = ctx.lua.get<sol::object>("close_status");
      if (status.get_type() == sol::type::string) {
        value = status.as<std::string>();
      }
    }
    std::lock_guard<std::mutex> lock(mutex_);
    close_status = std::move(value);
  }
  void close() noexcept override {}

  std::string get_close_status() {
    std::lock_guard<std::mutex> lock(mutex_);
    return close_status;
  }

  std::string close_status = "<unset>";

private:
  std::mutex mutex_;
};

class DriverModule final : public PluginHostModule {
public:
  Status install(const PluginModuleContext &ctx) override {
    std::lock_guard<std::mutex> lock(mutex_);
    executors_[ctx.plugin_id] = ctx.executor;
    return Status::success();
  }
  Status commit(const PluginModuleContext &) override {
    return Status::success();
  }
  void discard(const PluginModuleContext &) noexcept override {}
  void close() noexcept override {}

  std::shared_ptr<PluginExecutor> executor_for(const std::string &id) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = executors_.find(id);
    return it == executors_.end() ? nullptr : it->second;
  }

private:
  std::mutex mutex_;
  std::map<std::string, std::shared_ptr<PluginExecutor>> executors_;
};

struct LuaCallOutcome {
  LuaCallStatus status = LuaCallStatus::Error;
  std::string error;
  std::string value;
};

inline LuaCallOutcome call_function(const std::shared_ptr<PluginExecutor> &executor,
                             const std::string &name) {
  LuaCallOutcome outcome;
  if (!executor) {
    outcome.error = "缺少 executor";
    return outcome;
  }
  auto push = [name](sol::state_view lua) -> int {
    const sol::object fn = lua.get<sol::object>(name);
    if (fn.get_type() != sol::type::function) {
      return -1;
    }
    sol::stack::push(lua, fn);
    return 0;
  };
  auto read_results = [&outcome](sol::state_view lua, int count,
                                 std::string &read_error) -> bool {
    if (count < 1) {
      outcome.value.clear();
      return true;
    }
    const sol::object first =
        sol::stack::get<sol::object>(lua.lua_state(), 1);
    if (first.get_type() == sol::type::string) {
      outcome.value = first.as<std::string>();
    }
    (void)read_error;
    return true;
  };
  outcome.status =
      executor->call_lua(push, read_results, {}, outcome.error);
  return outcome;
}

// ---------------------------------------------------------------------------
// 可观测的测试字节流

struct WaitGate {
  std::mutex mutex;
  std::condition_variable cv;

  void notify() { cv.notify_all(); }
};

struct ReaderShared {
  std::string data;
  std::shared_ptr<WaitGate> gate;
  std::atomic<int> reads{0};
  std::atomic<int> seeks{0};
  std::atomic<int> prepares{0};
  std::atomic<int> aborts{0};
  std::atomic<bool> aborted{false};
  std::atomic<int64_t> offset{0};
  std::atomic<int64_t> size{-1};
  bool info_seekable = true;
  int64_t prepare_size = -1;
  bool prepare_fails = false;
  std::string prepare_fail_code = "internal";
  bool prepare_fail_retryable = false;
  bool block_reads = false;
  std::atomic<bool> release_reads{false};
  int64_t fail_after = -1;
  std::mutex seek_mutex;
  std::vector<int64_t> seek_positions;
};

inline ErrorCode code_from_name(const std::string &name) {
  if (name == "invalid_request") return ErrorCode::InvalidRequest;
  if (name == "unsupported") return ErrorCode::Unsupported;
  if (name == "provider_unavailable") return ErrorCode::ProviderUnavailable;
  if (name == "cancelled") return ErrorCode::Cancelled;
  if (name == "timeout") return ErrorCode::Timeout;
  if (name == "rate_limited") return ErrorCode::RateLimited;
  return ErrorCode::Internal;
}

inline musicd::Result<std::size_t, ByteIoError>
read_shared(const std::shared_ptr<ReaderShared> &s,
            musicd::io::ByteSpan buffer) {
  {
    std::lock_guard<std::mutex> lock(s->gate->mutex);
    s->reads.fetch_add(1);
  }
  s->gate->notify();
  if (s->block_reads) {
    std::unique_lock<std::mutex> lock(s->gate->mutex);
    s->gate->cv.wait(lock, [&] {
      return s->aborted.load() || s->release_reads.load();
    });
  }
  if (s->aborted.load()) {
    return musicd::Result<std::size_t, ByteIoError>::failure(
        ByteIoError::Aborted);
  }
  const int64_t offset = s->offset.load();
  if (s->fail_after >= 0 && offset >= s->fail_after) {
    return musicd::Result<std::size_t, ByteIoError>::failure(
        ByteIoError::Disconnected);
  }
  if (buffer.size() == 0 || offset >= static_cast<int64_t>(s->data.size())) {
    return musicd::Result<std::size_t, ByteIoError>::success(0);
  }
  const std::size_t available =
      s->data.size() - static_cast<std::size_t>(offset);
  const std::size_t count = std::min(buffer.size(), available);
  std::memcpy(buffer.data(), s->data.data() + offset, count);
  s->offset.store(offset + static_cast<int64_t>(count));
  return musicd::Result<std::size_t, ByteIoError>::success(count);
}

inline void abort_shared(const std::shared_ptr<ReaderShared> &s) noexcept {
  s->aborts.fetch_add(1);
  s->aborted.store(true);
  s->gate->notify();
}

inline musicd::Result<void, ByteIoError>
seek_shared(const std::shared_ptr<ReaderShared> &s, int64_t position) {
  {
    std::lock_guard<std::mutex> lock(s->gate->mutex);
    s->seeks.fetch_add(1);
  }
  {
    std::lock_guard<std::mutex> lock(s->seek_mutex);
    s->seek_positions.push_back(position);
  }
  s->gate->notify();
  if (s->aborted.load()) {
    return musicd::Result<void, ByteIoError>::failure(ByteIoError::Aborted);
  }
  if (position < 0) {
    return musicd::Result<void, ByteIoError>::failure(
        ByteIoError::InvalidArgument);
  }
  s->offset.store(position);
  return musicd::Result<void, ByteIoError>::success();
}

inline StreamInfo info_shared(const std::shared_ptr<ReaderShared> &s) {
  StreamInfo info;
  info.mime_type = "application/octet-stream";
  info.size_bytes = s->size.load();
  info.seekable = s->info_seekable;
  info.etag = std::nullopt;
  return info;
}

inline Status prepare_shared(const std::shared_ptr<ReaderShared> &s) {
  {
    std::lock_guard<std::mutex> lock(s->gate->mutex);
    s->prepares.fetch_add(1);
  }
  s->gate->notify();
  if (s->aborted.load()) {
    return Status::failure(musicd::io::to_error(ByteIoError::Aborted));
  }
  if (s->prepare_fails) {
    Error error = Error::make(code_from_name(s->prepare_fail_code),
                              "prepare failed");
    error.retryable = s->prepare_fail_retryable;
    return Status::failure(std::move(error));
  }
  if (s->prepare_size >= 0) {
    s->size.store(s->prepare_size);
  }
  return Status::success();
}

class PlainTestReader final : public IByteReader {
public:
  explicit PlainTestReader(std::shared_ptr<ReaderShared> shared)
      : shared_(std::move(shared)) {}
  musicd::Result<std::size_t, ByteIoError>
  read(musicd::io::ByteSpan buffer) override {
    return read_shared(shared_, buffer);
  }
  void abort() noexcept override { abort_shared(shared_); }

private:
  std::shared_ptr<ReaderShared> shared_;
};

class MetaOnlyTestReader final : public IByteReader, public IStreamMetadata {
public:
  explicit MetaOnlyTestReader(std::shared_ptr<ReaderShared> shared)
      : shared_(std::move(shared)) {}
  musicd::Result<std::size_t, ByteIoError>
  read(musicd::io::ByteSpan buffer) override {
    return read_shared(shared_, buffer);
  }
  void abort() noexcept override { abort_shared(shared_); }
  StreamInfo info() const override { return info_shared(shared_); }
  Status prepare() override { return prepare_shared(shared_); }

private:
  std::shared_ptr<ReaderShared> shared_;
};

class SeekableTestReader final : public IByteReader,
                                 public IStreamMetadata,
                                 public ISeekableReader {
public:
  explicit SeekableTestReader(std::shared_ptr<ReaderShared> shared)
      : shared_(std::move(shared)) {}
  musicd::Result<std::size_t, ByteIoError>
  read(musicd::io::ByteSpan buffer) override {
    return read_shared(shared_, buffer);
  }
  void abort() noexcept override { abort_shared(shared_); }
  StreamInfo info() const override { return info_shared(shared_); }
  Status prepare() override { return prepare_shared(shared_); }
  musicd::Result<void, ByteIoError> seek(int64_t position) override {
    return seek_shared(shared_, position);
  }

private:
  std::shared_ptr<ReaderShared> shared_;
};

// 测试支撑模块：注入 fixture 数据、可配置 reader 与等待辅助。
class TestSupportModule final : public PluginHostModule {
public:
  struct State {
    std::mutex mutex;
    std::vector<std::shared_ptr<ReaderShared>> probes;
    std::function<void()> wait_fn;
    std::shared_ptr<WaitGate> gate = std::make_shared<WaitGate>();
  };

  TestSupportModule() : state_(std::make_shared<State>()) {}

  Status install(const PluginModuleContext &ctx) override {
    sol::state_view lua(ctx.lua.lua_state());
    sol::table host = ctx.host_table;
    sol::table test = lua.create_table();

    sol::table fixtures = lua.create_table();
    const std::vector<std::pair<std::string, std::string>> files = {
        {"mp3", "sample.mp3"},       {"flac", "sample.flac"},
        {"m4a", "sample.m4a"},       {"ogg", "sample.ogg"},
        {"ogg_opus", "sample_opus.ogg"},
        {"wav", "sample.wav"},       {"notags_wav", "notags.wav"},
        {"notags_mp3", "notags.mp3"},
        {"aiff", "sample.aiff"},
        {"video_only", "video_only.m4a"},
    };
    try {
      for (const auto &entry : files) {
        fixtures[entry.first] = fixture_bytes(entry.second);
      }
    } catch (const std::exception &exc) {
      return Status::failure(Error::make(ErrorCode::Internal, exc.what()));
    }
    test["fixtures"] = fixtures;

    auto state = state_;
    auto executor = ctx.executor;
    test["reader"] =
        [state, executor](sol::this_state ts, std::string data,
                          sol::optional<sol::table> options) -> sol::object {
      sol::state_view view = ts;
      std::string mode = "seek";
      bool info_seekable = true;
      int64_t initial_size = static_cast<int64_t>(data.size());
      int64_t prepare_size = -1;
      bool prepare_fails = false;
      std::string prepare_fail_code = "internal";
      bool prepare_fail_retryable = false;
      bool block_reads = false;
      int64_t fail_after = -1;
      if (options) {
        sol::table opts = *options;
        auto read_string = [&opts](const char *key,
                                   const std::string &fallback) {
          const sol::object value = opts[key];
          if (value.valid() && value.get_type() == sol::type::string) {
            return value.as<std::string>();
          }
          return fallback;
        };
        auto read_int = [&opts](const char *key, int64_t fallback) {
          const sol::object value = opts[key];
          if (value.valid() &&
              value.get_type() == sol::type::number) {
            return static_cast<int64_t>(value.as<lua_Integer>());
          }
          return fallback;
        };
        auto read_bool = [&opts](const char *key, bool fallback) {
          const sol::object value = opts[key];
          if (value.valid() && value.get_type() == sol::type::boolean) {
            return value.as<bool>();
          }
          return fallback;
        };
        mode = read_string("mode", mode);
        info_seekable = read_bool("seekable", info_seekable);
        initial_size = read_int("initial_size", initial_size);
        prepare_size = read_int("prepare_size", prepare_size);
        prepare_fails = read_bool("prepare_fails", prepare_fails);
        prepare_fail_code =
            read_string("prepare_fail_code", prepare_fail_code);
        prepare_fail_retryable =
            read_bool("prepare_fail_retryable", prepare_fail_retryable);
        block_reads = read_bool("block", block_reads);
        fail_after = read_int("fail_after", fail_after);
      }

      auto shared = std::make_shared<ReaderShared>();
      shared->data = std::move(data);
      shared->gate = state->gate;
      shared->size.store(initial_size);
      shared->info_seekable = info_seekable;
      shared->prepare_size = prepare_size;
      shared->prepare_fails = prepare_fails;
      shared->prepare_fail_code = std::move(prepare_fail_code);
      shared->prepare_fail_retryable = prepare_fail_retryable;
      shared->block_reads = block_reads;
      shared->fail_after = fail_after;
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->probes.push_back(shared);
      }

      std::unique_ptr<IByteReader> reader;
      if (mode == "plain") {
        reader = std::make_unique<PlainTestReader>(shared);
      } else if (mode == "meta_only") {
        reader = std::make_unique<MetaOnlyTestReader>(shared);
      } else {
        reader = std::make_unique<SeekableTestReader>(shared);
      }
      return wrap_byte_reader(view, executor, std::move(reader));
    };

    test["wait"] = [state](sol::this_state) -> bool {
      std::function<void()> fn;
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        fn = state->wait_fn;
      }
      if (fn) {
        fn();
      }
      return true;
    };

    test["sleep_ms"] = [](sol::this_state, int ms) -> bool {
      if (ms > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
      }
      return true;
    };

    test["release_reads"] = [state](sol::this_state) -> bool {
      std::lock_guard<std::mutex> lock(state->mutex);
      for (const auto &probe : state->probes) {
        probe->release_reads.store(true);
        probe->gate->notify();
      }
      return true;
    };

    test["wait_probe_reads"] = [state](sol::this_state ts, int index,
                                       int count) -> bool {
      sol::state_view view = ts;
      std::unique_lock<std::mutex> lock(state->gate->mutex);
      const bool ok = state->gate->cv.wait_for(
          lock, std::chrono::milliseconds(5000), [&] {
            std::lock_guard<std::mutex> guard(state->mutex);
            if (index < 0 ||
                static_cast<std::size_t>(index) >= state->probes.size()) {
              return false;
            }
            return state->probes[static_cast<std::size_t>(index)]
                       ->reads.load() >= count;
          });
      if (!ok) {
        luaL_error(view.lua_state(), "等待测试 reader 读取超时");
      }
      return true;
    };

    test["wait_last_reads"] = [state](sol::this_state ts, int count) -> bool {
      sol::state_view view = ts;
      std::unique_lock<std::mutex> lock(state->gate->mutex);
      const bool ok = state->gate->cv.wait_for(
          lock, std::chrono::milliseconds(5000), [&] {
            std::lock_guard<std::mutex> guard(state->mutex);
            if (state->probes.empty()) {
              return false;
            }
            return state->probes.back()->reads.load() >= count;
          });
      if (!ok) {
        luaL_error(view.lua_state(), "等待测试 reader 读取超时");
      }
      return true;
    };

    test["wait_last_seeks"] = [state](sol::this_state ts, int count) -> bool {
      sol::state_view view = ts;
      std::unique_lock<std::mutex> lock(state->gate->mutex);
      const bool ok = state->gate->cv.wait_for(
          lock, std::chrono::milliseconds(5000), [&] {
            std::lock_guard<std::mutex> guard(state->mutex);
            if (state->probes.empty()) {
              return false;
            }
            return state->probes.back()->seeks.load() >= count;
          });
      if (!ok) {
        luaL_error(view.lua_state(), "等待测试 reader seek 超时");
      }
      return true;
    };

    host["test"] = test;
    return Status::success();
  }

  Status commit(const PluginModuleContext &) override {
    return Status::success();
  }
  void discard(const PluginModuleContext &) noexcept override {}
  void close() noexcept override {}

  void set_wait_fn(std::function<void()> fn) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->wait_fn = std::move(fn);
  }

  std::shared_ptr<ReaderShared> probe(std::size_t index) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (index >= state_->probes.size()) {
      return nullptr;
    }
    return state_->probes[index];
  }

  std::size_t probe_count() {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->probes.size();
  }

  void register_probe(const std::shared_ptr<ReaderShared> &probe) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    probe->gate = state_->gate;
    state_->probes.push_back(probe);
  }

  bool wait_last_reads(std::size_t index, int count,
                       int timeout_ms = 5000) {
    std::unique_lock<std::mutex> lock(state_->gate->mutex);
    return state_->gate->cv.wait_for(
        lock, std::chrono::milliseconds(timeout_ms), [&] {
          std::lock_guard<std::mutex> guard(state_->mutex);
          if (index >= state_->probes.size()) {
            return false;
          }
          return state_->probes[index]->reads.load() >= count;
        });
  }

private:
  std::shared_ptr<State> state_;
};

// ---------------------------------------------------------------------------
// 假存储读取器

class FakeStorage final : public IStorageReader {
public:
  using Opener =
      std::function<musicd::Result<std::unique_ptr<IByteReader>>(
          std::string_view, const OpenOptions &)>;

  void set_opener(Opener opener) {
    std::lock_guard<std::mutex> lock(mutex_);
    opener_ = std::move(opener);
  }

  void set_block_open(bool block) { block_open_.store(block); }

  musicd::Result<std::unique_ptr<IByteReader>>
  open(std::string_view entity_id, const OpenOptions &options) const override {
    open_calls_.fetch_add(1);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      opened_ids_.push_back(std::string(entity_id));
      started_.fetch_add(1);
    }
    cv_.notify_all();
    if (block_open_.load()) {
      while (!options.cancel || !options.cancel->stopped()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      cancelled_observed_.fetch_add(1);
      return musicd::Result<std::unique_ptr<IByteReader>>::failure(
          Error::make(ErrorCode::ProviderUnavailable, "open cancelled"));
    }
    Opener opener;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      opener = opener_;
    }
    if (!opener) {
      return musicd::Result<std::unique_ptr<IByteReader>>::failure(
          Error::make(ErrorCode::Internal, "no opener"));
    }
    return opener(entity_id, options);
  }

  int open_calls() const { return open_calls_.load(); }
  int started() const { return started_.load(); }
  int cancelled_observed() const { return cancelled_observed_.load(); }

  std::vector<std::string> opened_ids() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return opened_ids_;
  }

  bool wait_started(int count, int timeout_ms = 5000) const {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] {
      return started_.load() >= count;
    });
  }

private:
  mutable std::mutex mutex_;
  mutable std::condition_variable cv_;
  Opener opener_;
  mutable std::vector<std::string> opened_ids_;
  mutable std::atomic<int> open_calls_{0};
  mutable std::atomic<int> started_{0};
  mutable std::atomic<int> cancelled_observed_{0};
  std::atomic<bool> block_open_{false};
};

inline constexpr const char *kIdOk = "00000000-0000-0000-0000-0000000000aa";
inline constexpr const char *kId1 = "00000000-0000-0000-0000-000000000001";
inline constexpr const char *kId2 = "00000000-0000-0000-0000-000000000002";
inline constexpr const char *kId3 = "00000000-0000-0000-0000-000000000003";
inline constexpr const char *kId4 = "00000000-0000-0000-0000-000000000004";
inline constexpr const char *kId5 = "00000000-0000-0000-0000-000000000005";
inline constexpr const char *kId6 = "00000000-0000-0000-0000-000000000006";
inline constexpr const char *kId7 = "00000000-0000-0000-0000-000000000007";

} // namespace plugin_storage_metadata_test

#endif // MUSICD_TEST_PLUGIN_STORAGE_METADATA_TEST_SUPPORT_H
