// 通用 Lua 插件宿主。核心只负责：扫描插件目录、manifest/settings 校验、
// 沙箱、每插件 runner 线程与生命周期。媒体库、HTTP 等能力由扩展模块注入。
//
// 本文件不 include 任何 media 头文件；除协程调度等必须保留的 Lua C API
// 原语（已就地注释）外全部使用 sol2。扩展模块通过 PluginModuleContext
// 拿到 sol::state_view 与 host 表，但所有 install/commit/discard 都在插件
// 自己的 runner 线程上调用。

#include "plugin/plugin_host.h"

#include "core/json_util.h"
#include "core/lua_enums.h"
#include "plugin/byte_io.h"
#include "plugin/json_convert.h"

#include <sol/sol.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cctype>
#include <cstdint>
#include <deque>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

namespace musicd::plugin {
namespace {

constexpr std::size_t kMaxManifestBytes = 1024 * 1024;
constexpr std::size_t kMaxEntryBytes = 16 * 1024 * 1024;

struct PluginSpec {
  std::string id;
  std::filesystem::path directory;
  std::filesystem::path entry;
  Json::Value settings{Json::objectValue};
};

struct ScanResult {
  std::vector<PluginSpec> specs;
  std::vector<std::string> errors;
  std::size_t candidate_count = 0;
};

bool valid_plugin_id(const std::string &id) {
  if (id.empty() || id.size() > 64 || id == "." || id == "..") {
    return false;
  }
  for (unsigned char c : id) {
    if (!(std::isalnum(c) != 0 || c == '.' || c == '_' || c == '-')) {
      return false;
    }
  }
  return true;
}

std::string join_errors(const std::vector<std::string> &errors) {
  std::string out;
  for (std::size_t i = 0; i < errors.size(); ++i) {
    if (i != 0) {
      out += "; ";
    }
    out += errors[i];
  }
  return out;
}

bool read_file_limited(const std::filesystem::path &path, std::size_t limit,
                       std::string &out, std::string &error) {
  std::error_code ec;
  const auto size = std::filesystem::file_size(path, ec);
  if (ec) {
    error = "无法读取文件大小: " + path.string();
    return false;
  }
  if (size > limit) {
    error = "文件过大: " + path.string();
    return false;
  }
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    error = "无法打开文件: " + path.string();
    return false;
  }
  out.resize(static_cast<std::size_t>(size));
  if (size != 0) {
    in.read(out.data(), static_cast<std::streamsize>(size));
    if (!in) {
      error = "读取文件失败: " + path.string();
      return false;
    }
  }
  return true;
}

bool load_json_object(const std::filesystem::path &path, std::size_t limit,
                      Json::Value &out, std::string &error) {
  std::string text;
  if (!read_file_limited(path, limit, text, error)) {
    return false;
  }
  auto parsed = json_util::parse(text);
  if (!parsed || !parsed->isObject()) {
    error = "不是合法的 JSON 对象: " + path.string();
    return false;
  }
  out = std::move(*parsed);
  return true;
}

// settings.json 的顶层可以是任意合法 JSON 值（对象、数组、标量、null）。
bool load_json_value(const std::filesystem::path &path, std::size_t limit,
                     Json::Value &out, std::string &error) {
  std::string text;
  if (!read_file_limited(path, limit, text, error)) {
    return false;
  }
  auto parsed = json_util::parse(text);
  if (!parsed) {
    error = "不是合法的 JSON: " + path.string();
    return false;
  }
  if (!json_convert::json_depth_within_limit(*parsed)) {
    error = "JSON 嵌套层级过深: " + path.string();
    return false;
  }
  out = std::move(*parsed);
  return true;
}

ScanResult scan_plugins(const std::filesystem::path &root) {
  ScanResult scan;
  std::error_code ec;
  if (!std::filesystem::exists(root, ec)) {
    scan.errors.push_back("插件目录不存在: " + root.string());
    return scan;
  }
  if (!std::filesystem::is_directory(root, ec)) {
    scan.errors.push_back("插件路径不是目录: " + root.string());
    return scan;
  }

  std::vector<std::filesystem::path> dirs;
  std::filesystem::directory_iterator it(root, ec);
  if (ec) {
    scan.errors.push_back("无法扫描插件目录: " + root.string());
    return scan;
  }
  for (const auto &entry : it) {
    std::error_code item_ec;
    if (entry.is_directory(item_ec)) {
      dirs.push_back(entry.path());
    }
  }
  std::sort(dirs.begin(), dirs.end(),
            [](const std::filesystem::path &a, const std::filesystem::path &b) {
              return a.filename().string() < b.filename().string();
            });

  std::unordered_set<std::string> loaded_ids;
  for (const auto &plugin_dir : dirs) {
    std::error_code item_ec;
    const auto manifest_path = plugin_dir / "manifest.json";
    if (!std::filesystem::is_regular_file(manifest_path, item_ec)) {
      continue;
    }
    ++scan.candidate_count;
    const std::string label =
        "plugin '" + plugin_dir.filename().string() + "'";

    Json::Value manifest;
    std::string error;
    if (!load_json_object(manifest_path, kMaxManifestBytes, manifest, error)) {
      scan.errors.push_back(label + ": manifest: " + error);
      continue;
    }

    const Json::Value &id_value = manifest["id"];
    if (!id_value.isString()) {
      scan.errors.push_back(label + ": manifest.id 必须是字符串");
      continue;
    }
    const std::string id = id_value.asString();
    if (!valid_plugin_id(id)) {
      scan.errors.push_back(label +
                            ": manifest.id 非法（长度 1..64，仅 "
                            "[A-Za-z0-9._-]，且不能是 . 或 ..）");
      continue;
    }
    if (loaded_ids.count(id) != 0) {
      scan.errors.push_back(label + ": 重复的插件 id '" + id + "'");
      continue;
    }

    const Json::Value &entry_value = manifest["entry"];
    if (!entry_value.isString()) {
      scan.errors.push_back(label + ": manifest.entry 必须是字符串");
      continue;
    }
    const std::filesystem::path entry_rel(entry_value.asString());
    if (entry_rel.empty() || entry_rel.is_absolute()) {
      scan.errors.push_back(label + ": manifest.entry 必须是相对路径");
      continue;
    }

    const auto canonical_dir = std::filesystem::weakly_canonical(plugin_dir, item_ec);
    if (item_ec) {
      scan.errors.push_back(label + ": 无法解析插件目录");
      continue;
    }
    const auto canonical_entry =
        std::filesystem::weakly_canonical(plugin_dir / entry_rel, item_ec);
    if (item_ec) {
      scan.errors.push_back(label + ": 无法解析 manifest.entry");
      continue;
    }
    const auto relative_entry =
        std::filesystem::relative(canonical_entry, canonical_dir, item_ec);
    if (item_ec || relative_entry.empty() ||
        relative_entry.native().rfind("..", 0) == 0) {
      scan.errors.push_back(label + ": manifest.entry 必须位于插件目录内");
      continue;
    }
    if (!std::filesystem::is_regular_file(canonical_entry, item_ec)) {
      scan.errors.push_back(label + ": manifest.entry 不是普通文件");
      continue;
    }

    Json::Value settings{Json::objectValue};
    const auto settings_path = plugin_dir / "settings.json";
    if (std::filesystem::exists(settings_path, item_ec)) {
      std::string settings_error;
      if (!load_json_value(settings_path, kMaxSettingsBytes, settings,
                           settings_error)) {
        scan.errors.push_back(label + ": settings: " + settings_error);
        continue;
      }
    }

    loaded_ids.insert(id);
    scan.specs.push_back(
        PluginSpec{id, plugin_dir, canonical_entry, std::move(settings)});
  }
  return scan;
}

std::string take_lua_error(lua_State *L) {
  const sol::object error = sol::stack::get<sol::object>(L, -1);
  const std::string out = error.get_type() == sol::type::string
                              ? error.as<std::string>()
                              : "unknown Lua error";
  sol::stack::pop<sol::object>(L);
  return out;
}

bool open_sandbox(sol::state_view view) {
  view.open_libraries(sol::lib::base, sol::lib::string, sol::lib::table,
                      sol::lib::math, sol::lib::utf8);
  // open_libraries 还会把 base 本身注册成全局变量，一并清掉。
  const char *forbidden[] = {"base",   "print", "collectgarbage", "dofile",
                             "loadfile", "load", "require", "package",
                             "io",     "os",    "debug",        "coroutine",
                             "warn"};
  for (const char *name : forbidden) {
    view[name] = sol::nil;
  }
  return true;
}

// 受限模块加载：只允许从插件目录内按点分模块名加载 .lua 普通文件。
// 不暴露 package/load/loadfile，也不允许绝对路径、.. 或符号链接逃逸。
void install_plugin_require(sol::state_view view,
                            const std::filesystem::path &plugin_dir) {
  std::error_code ec;
  const auto root = std::filesystem::weakly_canonical(plugin_dir, ec);
  if (ec) {
    throw std::runtime_error("无法解析插件目录: " + plugin_dir.string());
  }
  sol::table registry = view.registry();
  registry["musicd.require.loaded"] = view.create_table();
  const auto loading = std::make_shared<std::unordered_set<std::string>>();

  view["require"] = [root, loading](sol::this_state ts,
                                    sol::variadic_args args) -> sol::object {
    lua_State *L = ts.lua_state();
    sol::state_view lua(L);
    if (args.size() != 1 ||
        args[0].get_type() != sol::type::string) {
      throw std::runtime_error("require 需要一个字符串模块名");
    }
    const std::string name = args[0].as<std::string>();
    if (name.empty() || name.size() > 512) {
      throw std::runtime_error("require 模块名非法");
    }

    std::vector<std::string> segments;
    std::size_t start = 0;
    while (true) {
      const std::size_t dot = name.find('.', start);
      const std::size_t end =
          dot == std::string::npos ? name.size() : dot;
      const std::string segment = name.substr(start, end - start);
      if (segment.empty()) {
        throw std::runtime_error("require 模块名非法: " + name);
      }
      for (unsigned char c : segment) {
        if (!(std::isalnum(c) != 0 || c == '_' || c == '-')) {
          throw std::runtime_error("require 模块名非法: " + name);
        }
      }
      segments.push_back(segment);
      if (dot == std::string::npos) {
        break;
      }
      start = dot + 1;
    }

    sol::table loaded = lua.registry()["musicd.require.loaded"];
    if (!loaded.valid()) {
      throw std::runtime_error("require 缓存不可用");
    }
    sol::object cached = loaded[name];
    if (cached.get_type() != sol::type::nil) {
      return cached;
    }
    if (!loading->insert(name).second) {
      throw std::runtime_error("检测到循环 require: " + name);
    }
    struct LoadingGuard {
      std::shared_ptr<std::unordered_set<std::string>> loading;
      std::string name;
      ~LoadingGuard() { loading->erase(name); }
    } guard{loading, name};

    std::filesystem::path relative;
    for (std::size_t i = 0; i < segments.size(); ++i) {
      const std::string filename =
          i + 1 == segments.size() ? segments[i] + ".lua" : segments[i];
      relative /= filename;
    }
    std::error_code path_ec;
    const auto candidate =
        std::filesystem::weakly_canonical(root / relative, path_ec);
    if (path_ec) {
      throw std::runtime_error("require 无法解析模块路径: " + name);
    }
    const auto inside = std::filesystem::relative(candidate, root, path_ec);
    bool escaped = path_ec || inside.empty() || inside.is_absolute();
    if (!escaped) {
      for (const auto &part : inside) {
        if (part == "..") {
          escaped = true;
          break;
        }
      }
    }
    if (escaped) {
      throw std::runtime_error("require 模块必须位于插件目录内: " + name);
    }
    if (!std::filesystem::is_regular_file(candidate, path_ec) || path_ec) {
      throw std::runtime_error("require 找不到模块文件: " + name);
    }

    std::string source;
    std::string read_error;
    if (!read_file_limited(candidate, kMaxEntryBytes, source, read_error)) {
      throw std::runtime_error("require 读取模块失败 '" + name +
                               "': " + read_error);
    }
    const std::string chunk_name = "@" + candidate.string();
    sol::load_result chunk_result =
        lua.load(source, chunk_name, sol::load_mode::text);
    if (!chunk_result.valid()) {
      throw std::runtime_error(
          "require 加载模块失败 '" + name +
          "': " + std::string(chunk_result.get<sol::error>().what()));
    }
    const sol::protected_function chunk =
        chunk_result.get<sol::protected_function>();
    const sol::protected_function_result result = chunk(name);
    if (!result.valid()) {
      throw std::runtime_error(
          "require 执行模块失败 '" + name +
          "': " + std::string(result.get<sol::error>().what()));
    }
    sol::object value(L, sol::lua_nil);
    if (result.return_count() > 0) {
      value = result.get<sol::object>();
    }
    if (value.get_type() == sol::type::nil) {
      value = sol::make_object(lua, true);
    }
    loaded[name] = value;
    return value;
  };
}

sol::table create_host_table(sol::state_view view, const std::string &plugin_id,
                             std::shared_ptr<PluginExecutor> executor) {
  lua_State *L = view.lua_state();
  sol::table host = view.create_table();

  const auto make_log = [plugin_id](const char *level) {
    return [plugin_id, level](sol::this_state ts) {
      std::cerr << "[plugin:" << plugin_id << "] [" << level << "] "
                << json_convert::tostring_at(ts.lua_state(), 1) << "\n";
    };
  };

  sol::table log = view.create_table();
  log["debug"] = make_log("debug");
  log["info"] = make_log("info");
  log["warn"] = make_log("warn");
  log["error"] = make_log("error");
  host["log"] = log;

  sol::table time = view.create_table();
  time["now_ms"] = []() -> lua_Integer {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return static_cast<lua_Integer>(
        std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
  };
  time["monotonic_ms"] = []() -> lua_Integer {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<lua_Integer>(
        std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
  };
  host["time"] = time;

  sol::table json = view.create_table();
  json["decode"] = [](sol::this_state ts, sol::variadic_args args)
      -> sol::variadic_results {
    lua_State *state = ts.lua_state();
    sol::variadic_results out;
    if (args.size() < 1) {
      throw std::runtime_error("host.json.decode 需要字符串参数");
    }
    const sol::object input = args[0];
    if (input.get_type() != sol::type::string &&
        input.get_type() != sol::type::number) {
      throw std::runtime_error("host.json.decode 需要字符串参数");
    }
    auto parsed = json_util::parse(input.as<std::string>());
    if (!parsed) {
      out.push_back(sol::object(state, sol::lua_nil));
      out.push_back(sol::make_object(state, std::string("invalid JSON")));
      return out;
    }
    std::string error;
    sol::object value = json_convert::json_to_lua(sol::state_view(state), *parsed, 0, error);
    if (!error.empty()) {
      out.push_back(sol::object(state, sol::lua_nil));
      out.push_back(sol::make_object(state, error));
      return out;
    }
    out.push_back(std::move(value));
    return out;
  };
  json["encode"] = [](sol::this_state ts, sol::variadic_args args)
      -> sol::variadic_results {
    lua_State *state = ts.lua_state();
    sol::variadic_results out;
    if (args.size() < 1) {
      out.push_back(sol::object(state, sol::lua_nil));
      out.push_back(
          sol::make_object(state, std::string("Lua 值无法转换为 JSON")));
      return out;
    }
    Json::Value value;
    std::unordered_set<const void *> seen;
    std::string error;
    const sol::object input = args[0];
    if (!json_convert::lua_to_json(input, value, 0, seen, error)) {
      out.push_back(sol::object(state, sol::lua_nil));
      out.push_back(sol::make_object(state, error));
      return out;
    }
    out.push_back(sol::make_object(state, json_util::dump(value)));
    return out;
  };
  host["json"] = json;

  sol::table coroutine = view.create_table();
  coroutine["spawn"] = [executor](sol::this_state ts,
                                  sol::variadic_args args)
      -> sol::variadic_results {
    lua_State *state = ts.lua_state();
    sol::state_view lua_view(state);
    sol::variadic_results out;
    if (args.size() != 1) {
      out.push_back(sol::object(state, sol::lua_nil));
      out.push_back(
          sol::make_object(state, "host.coroutine.spawn 需要一个函数参数"));
      return out;
    }
    sol::object handle;
    std::string code;
    std::string message;
    if (!executor->spawn_background(lua_view, args[0], handle, code,
                                    message)) {
      sol::table error = lua_view.create_table(0, 3);
      error["code"] = code;
      error["message"] = message;
      error["retryable"] = code == "provider_unavailable";
      out.push_back(sol::object(state, sol::lua_nil));
      out.push_back(error);
      return out;
    }
    out.push_back(handle);
    return out;
  };
  host["coroutine"] = coroutine;

  inject_byte_io(view, executor, host);

  // core 枚举由宿主直接注入；media 枚举由 MediaLibraryModule::install 合并。
  sol::stack::push(view, host);
  musicd::inject_core_lua_enums(view.lua_state(), -1);
  lua_pop(view.lua_state(), 1);

  return host;
}

constexpr std::int64_t kCloseDrainTimeoutMs = 2000;
constexpr std::int64_t kCloseForcedDrainMs = 200;

std::int64_t steady_now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

class Runner;

// 一次跨线程 call_lua 的完成状态。由调用线程创建，runner 或关闭路径负责
// 置位并唤醒调用线程。
struct LuaCall {
  bool done = false;
  LuaCallStatus status = LuaCallStatus::Error;
  std::string error;
  std::shared_ptr<RequestCancel> cancel;
};

// 后台协程的取消标记与句柄共享；cancel() 可重复调用。
struct BackgroundToken {
  std::atomic<bool> cancelled{false};
};

// runner 线程与其它线程共享的状态。扩展模块只通过 Executor 投递任务，
// 因此即使模块把 executor 持有到 runner 销毁之后，也只会得到 post=false。
struct ExecutorState {
  std::atomic<bool> alive{true};
  std::atomic<bool> finished{false};
  std::mutex mutex;
  std::condition_variable cv;
  std::deque<std::function<void()>> inbox;
  std::atomic<Runner *> runner{nullptr};
  // 尚未完成、正在等待 runner 处理的 call_lua。关闭时统一置为 Stopped，
  // 保证调用线程不会永久阻塞。
  std::vector<std::shared_ptr<LuaCall>> calls;
};

void finish_lua_call(const std::shared_ptr<ExecutorState> &state,
                     const std::shared_ptr<LuaCall> &call, LuaCallStatus status,
                     std::string error) {
  if (!call) {
    return;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (call->done) {
    return;
  }
  call->done = true;
  call->status = status;
  call->error = std::move(error);
  auto &calls = state->calls;
  calls.erase(std::remove(calls.begin(), calls.end(), call), calls.end());
  state->cv.notify_all();
}

class Executor final : public PluginExecutor {
public:
  explicit Executor(std::shared_ptr<ExecutorState> state)
      : state_(std::move(state)) {}

  bool alive() const noexcept override {
    return state_->alive.load(std::memory_order_relaxed);
  }

  bool post(std::function<void()> task) override {
    if (!task) {
      return !state_->finished.load(std::memory_order_acquire);
    }
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      if (state_->finished.load(std::memory_order_relaxed)) {
        return false;
      }
      state_->inbox.push_back(std::move(task));
    }
    state_->cv.notify_all();
    return true;
  }

  void track(std::shared_ptr<PluginAwaitable> awaitable) override;

  void bind_coroutine_cleanup(std::function<void()> cleanup) override;

  bool spawn_background(sol::state_view origin, sol::object fn,
                        sol::object &handle, std::string &error_code,
                        std::string &error_message) override;

  int await(std::shared_ptr<PluginAwaitable> awaitable) override;

  LuaCallStatus call_lua(
      const std::function<int(sol::state_view)> &push_call,
      const std::function<bool(sol::state_view, int, std::string &)>
          &read_results,
      std::shared_ptr<RequestCancel> cancel, std::string &error) override;

private:
  std::shared_ptr<ExecutorState> state_;
};

class Runner {
public:
  Runner(PluginSpec spec,
         std::vector<std::shared_ptr<PluginHostModule>> modules)
      : spec_(std::move(spec)), modules_(std::move(modules)),
        executor_state_(std::make_shared<ExecutorState>()),
        executor_(std::make_shared<Executor>(executor_state_)) {}

  ~Runner() { join(); }

  void start() {
    thread_ = std::thread([this]() { thread_main(); });
  }

  void wait_setup() {
    std::unique_lock<std::mutex> lock(executor_state_->mutex);
    executor_state_->cv.wait(lock, [this]() { return setup_done_; });
  }

  Status commit() {
    std::unique_lock<std::mutex> lock(executor_state_->mutex);
    if (finished_ || !setup_ok_) {
      return Status::failure(Error::make(
          ErrorCode::Internal,
          setup_error_.empty() ? "plugin setup failed" : setup_error_));
    }
    command_ = Command::Commit;
    executor_state_->cv.notify_all();
    executor_state_->cv.wait(lock,
                             [this]() { return commit_done_ || finished_; });
    if (commit_done_ && commit_ok_) {
      return Status::success();
    }
    return Status::failure(Error::make(
        ErrorCode::Internal,
        commit_error_.empty() ? "plugin commit failed" : commit_error_));
  }

  void request_close() {
    {
      std::lock_guard<std::mutex> lock(executor_state_->mutex);
      if (!finished_) {
        command_ = Command::Close;
      }
    }
    executor_state_->cv.notify_all();
  }

  void join() {
    if (thread_.joinable()) {
      thread_.join();
    }
  }

  bool setup_ok() {
    std::lock_guard<std::mutex> lock(executor_state_->mutex);
    return setup_ok_;
  }

  std::string error() {
    std::lock_guard<std::mutex> lock(executor_state_->mutex);
    if (!setup_error_.empty()) {
      return setup_error_;
    }
    return commit_error_;
  }

  const std::string &id() const noexcept { return spec_.id; }
  const std::filesystem::path &directory() const noexcept {
    return spec_.directory;
  }

private:
  friend class Executor;

  enum class Command { None, Commit, Close };

  // 一次宿主→Lua 调用。每个调用都有独立的 Lua 协程，因此同一个 Lua
  // 状态可以交错执行多个媒体库回调；挂起中的调用不阻塞其它调用。
  struct Coroutine {
    lua_State *co = nullptr;
    int ref = LUA_NOREF;
    bool started = false;
    bool done = false;
    bool failed = false;
    bool queued = false;
    bool background = false;
    int initial_args = 0;
    int result_count = 0;
    std::string error;
    std::shared_ptr<BackgroundToken> background_token;
    std::shared_ptr<PluginAwaitable> waiting;
    std::vector<std::shared_ptr<PluginAwaitable>> tracked;
    std::vector<std::function<void()>> cleanups;

    // 仅 call_lua 创建的协程使用；setup/close 协程这三个字段为空。
    std::shared_ptr<LuaCall> lua_call;
    std::function<bool(sol::state_view, int, std::string &)> read_results;
    std::shared_ptr<RequestCancel> cancel;
  };

  PluginModuleContext context() const {
    return PluginModuleContext{spec_.id, spec_.directory, sol::state_view(lua_),
                               host_table_, executor_, spec_.settings};
  }

  // Executor::track 的落点。只允许 runner 线程调用。
  void track(std::shared_ptr<PluginAwaitable> awaitable) {
    if (!awaitable) {
      return;
    }
    if (current_ == nullptr || current_->done) {
      awaitable->cancel();
      return;
    }
    if (awaitable->ready()) {
      return;
    }
    current_->tracked.push_back(std::move(awaitable));
  }

  // Executor::bind_coroutine_cleanup 的落点。只允许 runner 线程调用。
  void bind_coroutine_cleanup(std::function<void()> cleanup) {
    if (!cleanup) {
      return;
    }
    if (current_ == nullptr || current_->done) {
      try {
        cleanup();
      } catch (...) {
      }
      return;
    }
    current_->cleanups.push_back(std::move(cleanup));
  }

  bool in_runtime_coroutine() const noexcept {
    return current_ != nullptr && !current_->done &&
           (current_->lua_call != nullptr || current_->background);
  }

  std::size_t active_background_count() const noexcept {
    std::size_t count = 0;
    for (const auto &call : coroutines_) {
      if (call && call->background && !call->done) {
        ++count;
      }
    }
    return count;
  }

  // Executor::spawn_background 的落点。只允许 runner 线程调用。
  bool spawn_background(sol::state_view origin, sol::object fn,
                        sol::object &handle, std::string &error_code,
                        std::string &error_message) {
    if (!in_runtime_coroutine()) {
      error_code = "invalid_state";
      error_message = "host.coroutine.spawn 只能在插件运行期调用";
      return false;
    }
    if (fn.get_type() != sol::type::function) {
      error_code = "invalid_request";
      error_message = "host.coroutine.spawn 需要一个函数参数";
      return false;
    }
    if (active_background_count() >= 32) {
      error_code = "provider_unavailable";
      error_message = "后台协程数量已达上限 32";
      return false;
    }

    auto token = std::make_shared<BackgroundToken>();
    Coroutine *call = new_coroutine();
    call->background = true;
    call->background_token = token;

    sol::state_view co_view(call->co);
    sol::table ctx = co_view.create_table();
    ctx.set_function("cancelled", [token]() {
      return token->cancelled.load(std::memory_order_acquire);
    });
    sol::stack::push(call->co, fn);
    sol::stack::push(call->co, ctx);
    call->initial_args = 1;

    sol::table cancel_handle = origin.create_table();
    auto state = executor_state_;
    cancel_handle.set_function("cancel",
                               [state, token](sol::variadic_args) {
      token->cancelled.store(true, std::memory_order_release);
      Runner *runner =
          state->runner.load(std::memory_order_acquire);
      if (runner != nullptr) {
        runner->cancel_background(token);
      }
    });
    handle = cancel_handle;
    call->queued = true;
    runnable_.push_back(call);
    return true;
  }

  void cancel_background(const std::shared_ptr<BackgroundToken> &token) {
    if (!token) {
      return;
    }
    token->cancelled.store(true, std::memory_order_release);
    for (auto &owned : coroutines_) {
      Coroutine &call = *owned;
      if (!call.background || call.background_token != token || call.done) {
        continue;
      }
      if (!call.started) {
        call.done = true;
        call.queued = false;
        finish_coroutine(call);
        continue;
      }
      cancel_waiting(call);
      if (call.waiting && call.waiting->ready() && !call.queued) {
        call.queued = true;
        runnable_.push_back(&call);
      }
    }
  }

  // Executor::await 的落点。只允许 runner 线程、当前调用的 Lua C 函数内调用。
  // luaL_error 需要长跳回当前 Lua 调用栈，lua_yield 是协程调度原语，
  // sol2 没有等价封装，保留原始调用。
  int await_here(std::shared_ptr<PluginAwaitable> awaitable) {
    if (!awaitable) {
      if (current_ != nullptr && !current_->done) {
        return luaL_error(current_->co, "await 需要等待对象");
      }
      return 0;
    }
    if (current_ == nullptr || current_->done) {
      awaitable->cancel();
      return 0;
    }
    if (current_->waiting) {
      return luaL_error(current_->co, "同一协程只能有一个正在等待的对象");
    }
    if (current_->background && current_->background_token &&
        current_->background_token->cancelled.load(
            std::memory_order_acquire)) {
      current_->tracked.push_back(std::move(awaitable));
      current_->tracked.back()->cancel();
      return luaL_error(current_->co, "后台协程已取消");
    }
    // 被动取消：已经等待完成一次后，调用方若已放弃，不再挂起新的等待。
    // 正在等待的那一次仍会收到真实结果，脚本有机会检查 ctx.cancelled()。
    if (current_->lua_call && current_->cancel &&
        current_->cancel->should_stop()) {
      // 不再挂起新的等待；对象交给调用收尾统一取消。
      current_->tracked.push_back(std::move(awaitable));
      return luaL_error(current_->co, "插件调用已取消");
    }
    if (awaitable->ready()) {
      return awaitable->push_results(sol::state_view(current_->co));
    }
    current_->waiting = std::move(awaitable);
    // 协程原语：sol2 没有与手动调度器等价的 yield/resume 封装。
    return lua_yield(current_->co, 0);
  }

  Coroutine *new_coroutine() {
    // 协程原语：宿主自己调度协程，sol2 的 coroutine/thread 封装不提供
    // 这种手动 resume/yield 控制，因此集中在这里用 Lua C API。
    lua_State *co = lua_newthread(lua_);
    const int ref = luaL_ref(lua_, LUA_REGISTRYINDEX);
    auto call = std::make_unique<Coroutine>();
    call->co = co;
    call->ref = ref;
    coroutines_.push_back(std::move(call));
    return coroutines_.back().get();
  }

  void release_coroutine(Coroutine &call) noexcept {
    if (lua_ != nullptr && call.ref != LUA_NOREF) {
      // 与 new_coroutine 的 luaL_ref 配对；协程生命周期由宿主手动管理。
      luaL_unref(lua_, LUA_REGISTRYINDEX, call.ref);
    }
    call.ref = LUA_NOREF;
    call.co = nullptr;
  }

  void cancel_waiting(Coroutine &call) noexcept {
    if (call.waiting) {
      call.waiting->cancel();
    }
    for (auto &tracked : call.tracked) {
      if (tracked && !tracked->ready()) {
        tracked->cancel();
      }
    }
  }

  // 调用结束：仍未就绪的 awaitable 全部取消，等待对象清空。
  void finish_coroutine(Coroutine &call) noexcept {
    cancel_waiting(call);
    call.waiting.reset();
    call.tracked.clear();
    std::vector<std::function<void()>> cleanups;
    cleanups.swap(call.cleanups);
    for (auto &cleanup : cleanups) {
      try {
        cleanup();
      } catch (...) {
      }
    }
  }

  // 一次 call_lua 协程结束：把结果/失败映射回等待的调用线程。
  void finalize_call(Coroutine &call) {
    active_calls_.erase(&call);
    std::string error;
    LuaCallStatus status = LuaCallStatus::Ok;
    if (call.cancel && call.cancel->should_stop()) {
      status = LuaCallStatus::Stopped;
    } else if (call.failed) {
      status = LuaCallStatus::Error;
      error = call.error.empty() ? "Lua 调用失败" : call.error;
    } else if (call.read_results) {
      try {
        std::string read_error;
        if (!call.read_results(sol::state_view(call.co), call.result_count,
                               read_error)) {
          status = LuaCallStatus::Error;
          error = read_error.empty() ? "Lua 返回值不合法" : read_error;
        }
      } catch (const std::exception &exception) {
        status = LuaCallStatus::Error;
        error = exception.what();
      } catch (...) {
        status = LuaCallStatus::Error;
        error = "读取 Lua 返回值时抛出未知异常";
      }
      // 转换期间调用方也可能放弃；此时成功结果不再返回。
      if (status == LuaCallStatus::Ok && call.cancel &&
          call.cancel->should_stop()) {
        status = LuaCallStatus::Stopped;
        error.clear();
      }
    }
    // 栈上的 Lua 返回值可能持有 registry 引用；在协程释放前统一清空。
    if (call.co != nullptr) {
      lua_settop(call.co, 0);
    }
    finish_lua_call(executor_state_, call.lua_call, status, std::move(error));
    call.lua_call.reset();
    call.read_results = nullptr;
    call.cancel.reset();
  }

  void resume_coroutine(Coroutine &call) {
    if (call.done) {
      return;
    }
    int nargs = 0;
    if (call.started) {
      std::shared_ptr<PluginAwaitable> waiting = std::move(call.waiting);
      call.waiting.reset();
      if (waiting) {
        nargs = waiting->push_results(sol::state_view(call.co));
        if (nargs < 0) {
          nargs = 0;
        }
      }
    } else {
      call.started = true;
      nargs = call.initial_args;
    }

    current_ = &call;
    int result_count = 0;
    // 协程调度原语：宿主手动 resume/yield，集中保留 Lua C API。
    const int status = lua_resume(call.co, nullptr, nargs, &result_count);
    current_ = nullptr;
    call.result_count = result_count;

    if (status == LUA_YIELD) {
      if (!call.waiting) {
        call.failed = true;
        call.done = true;
        call.error = "协程挂起时没有等待对象";
      }
    } else if (status == LUA_OK) {
      call.done = true;
    } else {
      const sol::object message = sol::stack::get<sol::object>(call.co, -1);
      const std::string base = message.get_type() == sol::type::string
                                   ? message.as<std::string>()
                                   : "unknown Lua error";
      // sol2 没有 luaL_traceback 的等价封装，这里保留原始调用。
      luaL_traceback(call.co, call.co, base.c_str(), 1);
      call.error = take_lua_error(call.co);
      call.failed = true;
      call.done = true;
    }

    if (call.done) {
      if (call.background && call.failed &&
          !(call.background_token &&
            call.background_token->cancelled.load(
                std::memory_order_acquire))) {
        std::cerr << "[plugin:" << spec_.id
                  << "] [error] 后台协程异常: " << call.error << "\n";
      }
      finish_coroutine(call);
      if (call.lua_call) {
        finalize_call(call);
      }
    }
  }

  // Executor::call_lua 的落点：创建独立协程并把调用排入就绪队列。
  void start_call(
      const std::shared_ptr<LuaCall> &call,
      const std::function<int(sol::state_view)> &push_call,
      const std::function<bool(sol::state_view, int, std::string &)>
          &read_results) {
    if (!call || call->done) {
      return;
    }
    if (lua_ == nullptr || finished_ || !executor_->alive()) {
      finish_lua_call(executor_state_, call, LuaCallStatus::Stopped,
                      "插件已关闭");
      return;
    }
    if (call->cancel && call->cancel->should_stop()) {
      finish_lua_call(executor_state_, call, LuaCallStatus::Stopped, {});
      return;
    }

    Coroutine *coroutine = new_coroutine();
    coroutine->lua_call = call;
    coroutine->read_results = read_results;
    coroutine->cancel = call->cancel;

    int nargs = 0;
    try {
      nargs = push_call(sol::state_view(coroutine->co));
    } catch (const std::exception &exception) {
      coroutine->done = true;
      release_coroutine(*coroutine);
      finish_lua_call(executor_state_, call, LuaCallStatus::Error,
                      exception.what());
      return;
    } catch (...) {
      coroutine->done = true;
      release_coroutine(*coroutine);
      finish_lua_call(executor_state_, call, LuaCallStatus::Error,
                      "构造 Lua 调用时抛出未知异常");
      return;
    }
    if (nargs < 0) {
      coroutine->done = true;
      release_coroutine(*coroutine);
      finish_lua_call(executor_state_, call, LuaCallStatus::Error,
                      "Lua 回调不可用");
      return;
    }

    coroutine->initial_args = nargs;
    active_calls_.insert(coroutine);
    coroutine->queued = true;
    runnable_.push_back(coroutine);
  }

  // 释放已经结束的调用协程（setup/close 协程也会在这里顺带回收）。
  // 只在没有继续使用协程指针的调度点调用。
  void reap_calls() noexcept {
    for (auto it = coroutines_.begin(); it != coroutines_.end();) {
      if (!(*it)->done) {
        ++it;
        continue;
      }
      release_coroutine(**it);
      it = coroutines_.erase(it);
    }
  }

  // 驱动所有活动 call_lua 协程。每个调用独立挂起/恢复，互不阻塞。
  bool pump_calls() {
    for (;;) {
      run_inbox_tasks();
      reap_calls();
      if (finished_) {
        return false;
      }
      queue_ready_waiters();
      if (!runnable_.empty()) {
        Coroutine *next = runnable_.front();
        runnable_.pop_front();
        next->queued = false;
        resume_coroutine(*next);
        continue;
      }
      if (active_calls_.empty() && active_background_count() == 0) {
        return true;
      }
      if (command_pending()) {
        return true;
      }
      {
        std::unique_lock<std::mutex> lock(executor_state_->mutex);
        executor_state_->cv.wait(lock, [this]() {
          if (executor_state_->finished.load(std::memory_order_relaxed)) {
            return true;
          }
          if (command_ != Command::None ||
              !executor_state_->inbox.empty()) {
            return true;
          }
          for (const auto &call : coroutines_) {
            if (call && !call->done && call->waiting &&
                call->waiting->ready()) {
              return true;
            }
          }
          return false;
        });
      }
      if (finished_) {
        return false;
      }
    }
  }

  bool command_pending() const {
    std::lock_guard<std::mutex> lock(executor_state_->mutex);
    return command_ != Command::None;
  }

  // 关闭时强制取消所有后台协程，不再恢复执行。
  void stop_background_coroutines() noexcept {
    for (auto &owned : coroutines_) {
      Coroutine &call = *owned;
      if (!call.background || call.done) {
        continue;
      }
      if (call.background_token) {
        call.background_token->cancelled.store(true,
                                               std::memory_order_release);
      }
      cancel_waiting(call);
      if (call.co != nullptr) {
        lua_settop(call.co, 0);
      }
      call.done = true;
      call.queued = false;
      finish_coroutine(call);
    }
  }

  // 关闭前排空所有活动调用：取消等待、清栈并让调用线程拿到 Stopped。
  void stop_active_calls() noexcept {
    for (Coroutine *call : active_calls_) {
      if (!call) {
        continue;
      }
      cancel_waiting(*call);
      if (call->co != nullptr) {
        lua_settop(call->co, 0);
      }
      call->done = true;
      call->queued = false;
      finish_coroutine(*call);
      if (call->lua_call) {
        finish_lua_call(executor_state_, call->lua_call, LuaCallStatus::Stopped,
                        "插件已关闭");
        call->lua_call.reset();
      }
      call->read_results = nullptr;
      call->cancel.reset();
    }
    active_calls_.clear();
  }

  void queue_ready_waiters() {
    for (auto &call : coroutines_) {
      if (call->done || call->queued || !call->waiting) {
        continue;
      }
      if (call->waiting->ready()) {
        call->queued = true;
        runnable_.push_back(call.get());
      }
    }
  }

  static void run_tasks(std::deque<std::function<void()>> &tasks) noexcept {
    for (auto &task : tasks) {
      try {
        task();
      } catch (...) {
      }
    }
  }

  void run_inbox_tasks() noexcept {
    for (;;) {
      std::deque<std::function<void()>> tasks;
      {
        std::lock_guard<std::mutex> lock(executor_state_->mutex);
        if (executor_state_->inbox.empty()) {
          return;
        }
        tasks.swap(executor_state_->inbox);
      }
      run_tasks(tasks);
    }
  }

  bool wait_for_event(std::int64_t deadline_ms) {
    std::unique_lock<std::mutex> lock(executor_state_->mutex);
    auto awakened = [this]() {
      if (executor_state_->finished.load(std::memory_order_relaxed)) {
        return true;
      }
      if (!executor_state_->inbox.empty()) {
        return true;
      }
      for (const auto &call : coroutines_) {
        if (call->waiting && call->waiting->ready()) {
          return true;
        }
      }
      return false;
    };
    if (deadline_ms <= 0) {
      executor_state_->cv.wait(lock, awakened);
      return true;
    }
    const auto limit = std::chrono::steady_clock::time_point(
        std::chrono::milliseconds(deadline_ms));
    return executor_state_->cv.wait_until(lock, limit, awakened);
  }

  // 驱动调度循环，直到 target 完成（或到达绝对截止时间）。
  // target 为空时只清空一次就绪队列与 inbox，用于纯任务投递。
  bool pump(Coroutine *target, std::int64_t deadline_ms) {
    if (target != nullptr && !target->started && !target->queued) {
      target->queued = true;
      runnable_.push_back(target);
    }
    for (;;) {
      run_inbox_tasks();
      if (target != nullptr && target->done) {
        return true;
      }
      queue_ready_waiters();
      if (!runnable_.empty()) {
        Coroutine *next = runnable_.front();
        runnable_.pop_front();
        next->queued = false;
        resume_coroutine(*next);
        continue;
      }
      if (target == nullptr) {
        return true;
      }
      if (target->done) {
        return true;
      }
      if (!wait_for_event(deadline_ms)) {
        return false;
      }
    }
  }

  void thread_main() {
    executor_state_->runner.store(this, std::memory_order_release);
    const bool ok = run_setup();
    {
      std::lock_guard<std::mutex> lock(executor_state_->mutex);
      setup_ok_ = ok;
      setup_done_ = true;
    }
    executor_state_->cv.notify_all();
    if (!ok) {
      std::lock_guard<std::mutex> lock(executor_state_->mutex);
      finished_ = true;
      executor_state_->cv.notify_all();
      return;
    }

    for (;;) {
      Command command = Command::None;
      std::deque<std::function<void()>> tasks;
      {
        std::unique_lock<std::mutex> lock(executor_state_->mutex);
        executor_state_->cv.wait(lock, [this]() {
          return command_ != Command::None || finished_ ||
                 !executor_state_->inbox.empty();
        });
        if (!executor_state_->inbox.empty()) {
          tasks.swap(executor_state_->inbox);
        } else if (finished_) {
          return;
        } else {
          command = command_;
          command_ = Command::None;
        }
      }

      if (!tasks.empty()) {
        run_tasks(tasks);
        if (!pump_calls()) {
          return;
        }
        continue;
      }

      if (command == Command::Commit) {
        const bool committed = run_commit();
        {
          std::lock_guard<std::mutex> lock(executor_state_->mutex);
          commit_ok_ = committed;
          commit_done_ = true;
          if (!committed) {
            finished_ = true;
          }
        }
        executor_state_->cv.notify_all();
        if (!committed) {
          return;
        }
      } else if (command == Command::Close) {
        run_close();
        {
          std::lock_guard<std::mutex> lock(executor_state_->mutex);
          finished_ = true;
        }
        executor_state_->cv.notify_all();
        return;
      }
    }
  }

  bool run_setup() {
    // 自定义沙箱只打开部分库，因此不走 sol::state 的全量构造；这里保留
    // 原始 luaL_newstate，与 cleanup_lua 的 lua_close 配对。
    lua_ = luaL_newstate();
    if (lua_ == nullptr) {
      setup_error_ = "无法创建 Lua state";
      cleanup_lua();
      return false;
    }
    {
      const sol::state_view view(lua_);
      open_sandbox(view);
      install_plugin_require(view, spec_.directory);
      host_table_ = create_host_table(view, spec_.id, executor_);
    }
    bool ok = false;
    {
      // ctx 持有 sol::state_view / sol::table（析构会 unref），必须在
      // cleanup_lua 关闭 lua_State 之前销毁。
      const PluginModuleContext ctx = context();
      ok = run_setup_steps(ctx);
    }
    if (!ok) {
      cleanup_lua();
    }
    return ok;
  }

  bool run_setup_steps(const PluginModuleContext &ctx) {
    std::size_t installed = 0;
    for (; installed < modules_.size(); ++installed) {
      Status status = Status::success();
      try {
        status = modules_[installed]->install(ctx);
      } catch (const std::exception &exception) {
        setup_error_ =
            "模块 install 抛出异常: " + std::string(exception.what());
      } catch (...) {
        setup_error_ = "模块 install 抛出未知异常";
      }
      if (!status.ok()) {
        if (setup_error_.empty()) {
          setup_error_ = "模块 install 失败: " + status.error().message;
        }
        discard_modules(ctx, installed + 1);
        return false;
      }
    }

    std::string error;
    if (!load_entry(error)) {
      setup_error_ = error;
      discard_modules(ctx, modules_.size());
      return false;
    }
    if (!run_setup_coroutine(error)) {
      setup_error_ = error;
      discard_modules(ctx, modules_.size());
      return false;
    }
    return true;
  }

  bool load_entry(std::string &error) {
    std::string source;
    if (!read_file_limited(spec_.entry, kMaxEntryBytes, source, error)) {
      return false;
    }
    const std::string chunk_name = "@" + spec_.entry.string();
    sol::state_view view(lua_);
    sol::load_result loaded =
        view.load(source, chunk_name, sol::load_mode::text);
    if (!loaded.valid()) {
      error = "加载入口失败: " + std::string(loaded.get<sol::error>().what());
      return false;
    }
    const sol::protected_function chunk = loaded.get<sol::protected_function>();
    const sol::protected_function_result result = chunk();
    if (!result.valid()) {
      error = "执行入口失败: " + std::string(result.get<sol::error>().what());
      return false;
    }
    const sol::object setup_fn = view["setup"];
    if (setup_fn.get_type() != sol::type::function) {
      error = "入口没有定义 setup(host, settings)";
      return false;
    }
    return true;
  }

  bool run_setup_coroutine(std::string &error) {
    // lua_gettop/lua_settop 用于保存并清理主状态与协程栈顶；sol2 没有
    // 等价的 set_top 封装（栈清理必须精确恢复到指定高度）。
    const int stack_top = lua_gettop(lua_);
    const sol::state_view view(lua_);
    Coroutine *call = new_coroutine();

    const sol::object setup_fn = view["setup"];
    const sol::object settings = json_convert::json_to_lua(view, spec_.settings, 0, error);
    if (!error.empty()) {
      lua_settop(lua_, stack_top);
      release_coroutine(*call);
      return false;
    }
    sol::stack::push(call->co, setup_fn);
    sol::stack::push(call->co, host_table_);
    sol::stack::push(call->co, settings);
    call->initial_args = 2;

    if (!pump(call, 0)) {
      error = "setup 等待超时";
      cancel_waiting(*call);
      lua_settop(lua_, stack_top);
      release_coroutine(*call);
      return false;
    }
    if (call->failed) {
      error = "setup 失败: " + call->error;
      lua_settop(lua_, stack_top);
      release_coroutine(*call);
      return false;
    }

    if (call->result_count >= 1) {
      const sol::object first = sol::stack::get<sol::object>(call->co, 1);
      const bool false_result =
          first.get_type() == sol::type::lua_nil ||
          (first.get_type() == sol::type::boolean && !first.as<bool>());
      if (false_result) {
        std::string message = "setup 返回 false";
        if (call->result_count >= 2) {
          const sol::object second = sol::stack::get<sol::object>(call->co, 2);
          if (second.get_type() == sol::type::string) {
            message = second.as<std::string>();
          }
        }
        error = "setup 失败: " + message;
        lua_settop(lua_, stack_top);
        release_coroutine(*call);
        return false;
      }
    }

    lua_settop(call->co, 0);
    lua_settop(lua_, stack_top);
    release_coroutine(*call);
    return true;
  }

  bool run_commit() {
    bool ok = false;
    {
      const PluginModuleContext ctx = context();
      ok = run_commit_steps(ctx);
    }
    if (!ok) {
      cleanup_lua();
    }
    return ok;
  }

  bool run_commit_steps(const PluginModuleContext &ctx) {
    for (const auto &module : modules_) {
      Status status = Status::success();
      try {
        status = module->commit(ctx);
      } catch (const std::exception &exception) {
        commit_error_ =
            "模块 commit 抛出异常: " + std::string(exception.what());
      } catch (...) {
        commit_error_ = "模块 commit 抛出未知异常";
      }
      if (!status.ok()) {
        if (commit_error_.empty()) {
          commit_error_ = "模块 commit 失败: " + status.error().message;
        }
        discard_modules(ctx, modules_.size());
        return false;
      }
    }
    return true;
  }

  void run_close() {
    // close 阶段不再允许新的异步操作，但在途请求的取消仍需要 post 唤醒，
    // 因此只关 alive，finished 留到 cleanup_lua。
    executor_state_->alive.store(false, std::memory_order_relaxed);
    stop_active_calls();
    stop_background_coroutines();
    run_close_script();
    {
      // ctx 持有 sol2 引用，必须在 cleanup_lua 关闭 lua_State 前销毁。
      const PluginModuleContext ctx = context();
      discard_modules(ctx, modules_.size());
    }
    cleanup_lua();
  }

  void run_close_script() {
    if (lua_ == nullptr) {
      return;
    }
    const sol::state_view view(lua_);
    const sol::object close_fn = view["close"];
    if (close_fn.get_type() != sol::type::function) {
      return;
    }
    Coroutine *call = new_coroutine();
    sol::stack::push(call->co, close_fn);
    call->initial_args = 0;

    bool completed = pump(call, steady_now_ms() + kCloseDrainTimeoutMs);
    if (!completed) {
      cancel_waiting(*call);
      completed = pump(call, steady_now_ms() + kCloseForcedDrainMs);
    }
    if (!completed) {
      std::cerr << "[plugin:" << spec_.id
                << "] [warn] close 未能在超时前完成\n";
    } else if (call->failed) {
      std::cerr << "[plugin:" << spec_.id
                << "] [warn] close 失败: " << call->error << "\n";
    }
    if (call->co != nullptr) {
      lua_settop(call->co, 0);
    }
    release_coroutine(*call);
  }

  void discard_modules(const PluginModuleContext &ctx,
                       std::size_t count) noexcept {
    if (discarded_) {
      return;
    }
    discarded_ = true;
    if (count > modules_.size()) {
      count = modules_.size();
    }
    for (std::size_t i = count; i-- > 0;) {
      try {
        modules_[i]->discard(ctx);
      } catch (...) {
      }
    }
  }

  void cleanup_lua() noexcept {
    if (executor_state_) {
      {
        std::lock_guard<std::mutex> lock(executor_state_->mutex);
        executor_state_->finished.store(true, std::memory_order_release);
        executor_state_->runner.store(nullptr, std::memory_order_release);
        executor_state_->inbox.clear();
        // 还在排队、尚未进入 runner 的调用也必须在关闭时完成。
        for (auto &call : executor_state_->calls) {
          if (!call || call->done) {
            continue;
          }
          call->done = true;
          call->status = LuaCallStatus::Stopped;
          call->error = "插件已关闭";
        }
        executor_state_->calls.clear();
      }
      executor_state_->alive.store(false, std::memory_order_relaxed);
      executor_state_->cv.notify_all();
    }
    current_ = nullptr;
    coroutines_.clear();
    runnable_.clear();
    if (lua_ != nullptr) {
      // 先中止尚未转移给 C++ 的字节 reader，再销毁 Lua 状态。
      cleanup_byte_io(sol::state_view(lua_));
      // host_table_ 是 sol::table（持有 registry 引用），必须在关闭状态前释放。
      host_table_ = sol::table();
      // 与 run_setup 的 luaL_newstate 配对；此时 sol2 引用均已销毁。
      lua_close(lua_);
      lua_ = nullptr;
    }
  }

  PluginSpec spec_;
  std::vector<std::shared_ptr<PluginHostModule>> modules_;
  std::shared_ptr<ExecutorState> executor_state_;
  std::shared_ptr<Executor> executor_;

  std::thread thread_;
  std::deque<std::unique_ptr<Coroutine>> coroutines_;
  std::deque<Coroutine *> runnable_;
  std::unordered_set<Coroutine *> active_calls_;
  Coroutine *current_ = nullptr;

  bool setup_done_ = false;
  bool setup_ok_ = false;
  bool commit_done_ = false;
  bool commit_ok_ = false;
  bool finished_ = false;
  bool discarded_ = false;
  Command command_ = Command::None;
  std::string setup_error_;
  std::string commit_error_;

  lua_State *lua_ = nullptr;
  sol::table host_table_;
};

void Executor::track(std::shared_ptr<PluginAwaitable> awaitable) {
  Runner *runner = state_->runner.load(std::memory_order_acquire);
  if (runner == nullptr) {
    if (awaitable) {
      awaitable->cancel();
    }
    return;
  }
  runner->track(std::move(awaitable));
}

void Executor::bind_coroutine_cleanup(std::function<void()> cleanup) {
  Runner *runner = state_->runner.load(std::memory_order_acquire);
  if (runner == nullptr) {
    if (cleanup) {
      try {
        cleanup();
      } catch (...) {
      }
    }
    return;
  }
  runner->bind_coroutine_cleanup(std::move(cleanup));
}

bool Executor::spawn_background(sol::state_view origin, sol::object fn,
                                sol::object &handle, std::string &error_code,
                                std::string &error_message) {
  Runner *runner = state_->runner.load(std::memory_order_acquire);
  if (runner == nullptr) {
    error_code = "invalid_state";
    error_message = "插件已关闭";
    return false;
  }
  return runner->spawn_background(origin, fn, handle, error_code,
                                  error_message);
}

int Executor::await(std::shared_ptr<PluginAwaitable> awaitable) {
  Runner *runner = state_->runner.load(std::memory_order_acquire);
  if (runner == nullptr) {
    if (awaitable) {
      awaitable->cancel();
    }
    return 0;
  }
  return runner->await_here(std::move(awaitable));
}

LuaCallStatus Executor::call_lua(
    const std::function<int(sol::state_view)> &push_call,
    const std::function<bool(sol::state_view, int, std::string &)>
        &read_results,
    std::shared_ptr<RequestCancel> cancel, std::string &error) {
  error.clear();
  if (!push_call) {
    error = "call_lua 需要构造参数的回调";
    return LuaCallStatus::Error;
  }
  if (cancel && cancel->should_stop()) {
    return LuaCallStatus::Stopped;
  }

  auto call = std::make_shared<LuaCall>();
  call->cancel = cancel;

  // 在把任务交给 runner 之前订阅取消；回调只负责唤醒这里的条件变量。
  // 回调可能加锁 state_->mutex，因此必须在函数结束前（等待锁已释放后）
  // 才销毁订阅句柄。
  RequestCancel::Subscription subscription;
  if (cancel) {
    subscription = cancel->on_cancel([state = state_]() {
      std::lock_guard<std::mutex> lock(state->mutex);
      state->cv.notify_all();
    });
  }

  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->finished.load(std::memory_order_relaxed)) {
      error = "插件已关闭";
      return LuaCallStatus::Stopped;
    }
    if (cancel && cancel->stopped()) {
      error = "调用已取消";
      return LuaCallStatus::Stopped;
    }
    state_->calls.push_back(call);
    state_->inbox.push_back(
        [state = state_, call, push_call, read_results]() {
          Runner *runner = state->runner.load(std::memory_order_acquire);
          if (runner == nullptr) {
            finish_lua_call(state, call, LuaCallStatus::Stopped, "插件已关闭");
            return;
          }
          runner->start_call(call, push_call, read_results);
        });
  }
  state_->cv.notify_all();

  LuaCallStatus status = LuaCallStatus::Error;
  {
    std::unique_lock<std::mutex> lock(state_->mutex);
    for (;;) {
      if (cancel && cancel->stopped()) {
        status = LuaCallStatus::Stopped;
        error = "调用已取消";
        break;
      }
      if (call->done) {
        status = call->status;
        error = call->error;
        break;
      }
      if (!cancel) {
        state_->cv.wait(lock, [&call] { return call->done; });
        continue;
      }
      const auto deadline = cancel->deadline();
      if (!deadline.has_value()) {
        state_->cv.wait(lock, [&call, &cancel] {
          return call->done || cancel->stopped();
        });
        continue;
      }
      const auto deadline_time = std::chrono::steady_clock::time_point(
          std::chrono::milliseconds(*deadline));
      const bool signaled = state_->cv.wait_until(
          lock, deadline_time,
          [&call, &cancel] { return call->done || cancel->stopped(); });
      if (!signaled) {
        // should_stop() 可能把到期落成 Deadline 并同步触发取消回调；
        // 回调会尝试锁 state_->mutex，所以必须先在锁外调用。
        lock.unlock();
        cancel->should_stop();
        lock.lock();
      }
    }
  }
  // subscription 在这里之后析构；此时 state_->mutex 已释放，即使取消回调
  // 正在另一个线程执行也可以安全等待其返回。
  return status;
}

} // namespace

struct PluginHost::Impl {
  explicit Impl(PluginHostOptions options_in)
      : options(std::move(options_in)) {}

  ~Impl() { close(); }

  Result<LoadResult> load_all() {
    if (closed) {
      return Result<LoadResult>::failure(
          Error::make(ErrorCode::Internal, "plugin host 已关闭"));
    }
    if (load_called) {
      return Result<LoadResult>::failure(
          Error::make(ErrorCode::InvalidRequest, "load_all 只能调用一次"));
    }
    load_called = true;

    if (options.plugins_dir.empty()) {
      return Result<LoadResult>::success(LoadResult{});
    }

    ScanResult scan = scan_plugins(options.plugins_dir);
    LoadResult result;
    result.errors = scan.errors;

    for (auto &spec : scan.specs) {
      auto runner =
          std::make_unique<Runner>(std::move(spec), options.modules);
      try {
        runner->start();
      } catch (const std::exception &exception) {
        result.errors.push_back("plugin '" + runner->id() +
                                "': 启动 runner 失败: " +
                                exception.what());
        continue;
      }
      runners.push_back(std::move(runner));
    }

    for (auto &runner : runners) {
      runner->wait_setup();
    }

    for (auto &runner : runners) {
      if (!runner->setup_ok()) {
        result.errors.push_back("plugin '" + runner->id() + "': " +
                                runner->error());
        continue;
      }
      const Status status = runner->commit();
      if (!status.ok()) {
        result.errors.push_back("plugin '" + runner->id() + "': " +
                                status.error().message);
        continue;
      }
      result.plugins.push_back(
          LoadedPlugin{runner->id(), runner->directory()});
    }

    const bool fatal =
        options.strict
            ? !result.errors.empty()
            : (options.fail_if_all_failed && scan.candidate_count > 0 &&
               result.plugins.empty());
    if (fatal) {
      const std::string message =
          "plugin load failed: " + join_errors(result.errors);
      close();
      return Result<LoadResult>::failure(
          Error::make(ErrorCode::Internal, message));
    }
    return Result<LoadResult>::success(std::move(result));
  }

  void close() noexcept {
    if (closed) {
      return;
    }
    closed = true;
    for (auto &runner : runners) {
      runner->request_close();
    }
    for (auto &runner : runners) {
      runner->join();
    }
    // 先关闭模块，再销毁 runner：模块可能仍持有 executor，
    // 销毁后 post 只会返回 false，不会访问已释放的 runner。
    for (auto it = options.modules.rbegin(); it != options.modules.rend(); ++it) {
      try {
        (*it)->close();
      } catch (...) {
      }
    }
    runners.clear();
  }

  PluginHostOptions options;
  bool load_called = false;
  bool closed = false;
  std::vector<std::unique_ptr<Runner>> runners;
};

PluginHost::PluginHost(PluginHostOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

PluginHost::~PluginHost() {
  if (impl_ != nullptr) {
    impl_->close();
  }
}

Result<LoadResult> PluginHost::load_all() {
  if (impl_ == nullptr) {
    return Result<LoadResult>::failure(
        Error::make(ErrorCode::Internal, "plugin host 未初始化"));
  }
  return impl_->load_all();
}

void PluginHost::close() noexcept {
  if (impl_ != nullptr) {
    impl_->close();
  }
}

} // namespace musicd::plugin
