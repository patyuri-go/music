// 通用 Lua 插件宿主。核心只负责：扫描插件目录、manifest/settings 校验、
// 沙箱、每插件 runner 线程与生命周期。媒体库、HTTP 等能力由扩展模块注入。
//
// 本文件不 include 任何 media 头文件；Lua 只在这里出现，扩展模块通过
// PluginModuleContext 拿到 lua_State*，但所有 install/commit/discard 都在
// 插件自己的 runner 线程上调用。

#include "plugin/plugin_host.h"

#include "core/json_util.h"

#include <lua.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cctype>
#include <cstdint>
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
constexpr std::size_t kMaxSettingsBytes = 1024 * 1024;
constexpr std::size_t kMaxEntryBytes = 16 * 1024 * 1024;
constexpr int kMaxJsonDepth = 128;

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
      if (!load_json_object(settings_path, kMaxSettingsBytes, settings,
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
  const char *message = lua_tostring(L, -1);
  std::string out = message != nullptr ? message : "unknown Lua error";
  lua_pop(L, 1);
  return out;
}

bool open_sandbox(lua_State *L) {
  luaL_requiref(L, "_G", luaopen_base, 1);
  lua_pop(L, 1);
  luaL_requiref(L, "string", luaopen_string, 1);
  lua_pop(L, 1);
  luaL_requiref(L, "table", luaopen_table, 1);
  lua_pop(L, 1);
  luaL_requiref(L, "math", luaopen_math, 1);
  lua_pop(L, 1);
  luaL_requiref(L, "utf8", luaopen_utf8, 1);
  lua_pop(L, 1);

  const char *forbidden[] = {
      "print", "collectgarbage", "dofile", "loadfile", "load",
      "require", "package", "io", "os", "debug", "coroutine", "warn"};
  for (const char *name : forbidden) {
    lua_pushnil(L);
    lua_setglobal(L, name);
  }
  return true;
}

bool push_json(lua_State *L, const Json::Value &value, int depth,
               std::string &error) {
  if (depth > kMaxJsonDepth) {
    error = "JSON 嵌套层级过深";
    return false;
  }
  switch (value.type()) {
  case Json::nullValue:
    lua_pushnil(L);
    return true;
  case Json::booleanValue:
    lua_pushboolean(L, value.asBool() ? 1 : 0);
    return true;
  case Json::intValue:
    lua_pushinteger(L, static_cast<lua_Integer>(value.asInt64()));
    return true;
  case Json::uintValue: {
    const auto number = value.asUInt64();
    if (number <= static_cast<Json::UInt64>(LUA_MAXINTEGER)) {
      lua_pushinteger(L, static_cast<lua_Integer>(number));
    } else {
      lua_pushnumber(L, static_cast<lua_Number>(number));
    }
    return true;
  }
  case Json::realValue:
    lua_pushnumber(L, value.asDouble());
    return true;
  case Json::stringValue: {
    const std::string text = value.asString();
    lua_pushlstring(L, text.data(), text.size());
    return true;
  }
  case Json::arrayValue: {
    const auto size = value.size();
    lua_createtable(L, static_cast<int>(size), 0);
    for (Json::ArrayIndex i = 0; i < size; ++i) {
      if (!push_json(L, value[i], depth + 1, error)) {
        return false;
      }
      lua_rawseti(L, -2, static_cast<lua_Integer>(i) + 1);
    }
    return true;
  }
  case Json::objectValue: {
    const auto names = value.getMemberNames();
    lua_createtable(L, 0, static_cast<int>(names.size()));
    for (const auto &name : names) {
      lua_pushlstring(L, name.data(), name.size());
      if (!push_json(L, value[name], depth + 1, error)) {
        return false;
      }
      lua_rawset(L, -3);
    }
    return true;
  }
  }
  error = "未知的 JSON 类型";
  return false;
}

bool lua_to_json(lua_State *L, int index, Json::Value &out, int depth,
                 std::unordered_set<const void *> &seen, std::string &error) {
  if (depth > kMaxJsonDepth) {
    error = "Lua 表嵌套层级过深";
    return false;
  }
  const int absolute = lua_absindex(L, index);
  switch (lua_type(L, absolute)) {
  case LUA_TNIL:
    out = Json::Value();
    return true;
  case LUA_TBOOLEAN:
    out = Json::Value(lua_toboolean(L, absolute) != 0);
    return true;
  case LUA_TNUMBER:
    if (lua_isinteger(L, absolute)) {
      out = Json::Value(static_cast<Json::Int64>(lua_tointeger(L, absolute)));
    } else {
      out = Json::Value(static_cast<double>(lua_tonumber(L, absolute)));
    }
    return true;
  case LUA_TSTRING: {
    std::size_t length = 0;
    const char *text = lua_tolstring(L, absolute, &length);
    out = Json::Value(std::string(text, length));
    return true;
  }
  case LUA_TTABLE: {
    const void *identity = lua_topointer(L, absolute);
    if (!seen.insert(identity).second) {
      error = "Lua 表存在循环引用";
      return false;
    }

    bool all_integer_keys = true;
    lua_Integer count = 0;
    lua_Integer maximum = 0;
    lua_pushnil(L);
    while (lua_next(L, absolute) != 0) {
      if (lua_type(L, -2) == LUA_TNUMBER && lua_isinteger(L, -2)) {
        const lua_Integer key = lua_tointeger(L, -2);
        if (key <= 0) {
          all_integer_keys = false;
        }
        ++count;
        if (key > maximum) {
          maximum = key;
        }
      } else {
        all_integer_keys = false;
      }
      lua_pop(L, 1);
    }

    if (all_integer_keys && count == maximum && maximum > 0) {
      out = Json::Value(Json::arrayValue);
      for (lua_Integer i = 1; i <= maximum; ++i) {
        lua_rawgeti(L, absolute, i);
        Json::Value item;
        if (!lua_to_json(L, -1, item, depth + 1, seen, error)) {
          lua_pop(L, 1);
          seen.erase(identity);
          return false;
        }
        lua_pop(L, 1);
        out.append(std::move(item));
      }
    } else {
      out = Json::Value(Json::objectValue);
      lua_pushnil(L);
      while (lua_next(L, absolute) != 0) {
        std::string key;
        if (lua_type(L, -2) == LUA_TSTRING) {
          std::size_t length = 0;
          const char *text = lua_tolstring(L, -2, &length);
          key.assign(text, length);
        } else if (lua_type(L, -2) == LUA_TNUMBER) {
          lua_pushvalue(L, -2);
          std::size_t length = 0;
          const char *text = lua_tolstring(L, -1, &length);
          key.assign(text, length);
          lua_pop(L, 1);
        } else {
          error = "Lua 表的键必须是字符串或数字";
          lua_pop(L, 2);
          seen.erase(identity);
          return false;
        }
        Json::Value item;
        if (!lua_to_json(L, -1, item, depth + 1, seen, error)) {
          lua_pop(L, 2);
          seen.erase(identity);
          return false;
        }
        out[key] = std::move(item);
        lua_pop(L, 1);
      }
    }
    seen.erase(identity);
    return true;
  }
  default:
    error = "Lua 值无法转换为 JSON";
    return false;
  }
}

int host_log(lua_State *L) {
  const char *level = lua_tostring(L, lua_upvalueindex(1));
  const char *plugin_id = lua_tostring(L, lua_upvalueindex(2));
  std::size_t length = 0;
  const char *message = luaL_tolstring(L, 1, &length);
  std::cerr << "[plugin:" << (plugin_id != nullptr ? plugin_id : "?")
            << "] [" << (level != nullptr ? level : "info") << "] "
            << std::string(message != nullptr ? message : "", length) << "\n";
  lua_pop(L, 1);
  return 0;
}

void push_log_function(lua_State *L, const std::string &plugin_id,
                       const char *level) {
  lua_pushstring(L, level);
  lua_pushlstring(L, plugin_id.data(), plugin_id.size());
  lua_pushcclosure(L, host_log, 2);
}

int host_time_now_ms(lua_State *L) {
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  const auto millis =
      std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
  lua_pushinteger(L, static_cast<lua_Integer>(millis));
  return 1;
}

int host_time_monotonic_ms(lua_State *L) {
  const auto now = std::chrono::steady_clock::now().time_since_epoch();
  const auto millis =
      std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
  lua_pushinteger(L, static_cast<lua_Integer>(millis));
  return 1;
}

int host_json_decode(lua_State *L) {
  std::size_t length = 0;
  const char *text = luaL_checklstring(L, 1, &length);
  auto parsed = json_util::parse(std::string_view(text, length));
  if (!parsed) {
    lua_pushnil(L);
    lua_pushstring(L, "invalid JSON");
    return 2;
  }
  std::string error;
  if (!push_json(L, *parsed, 0, error)) {
    lua_pushnil(L);
    lua_pushlstring(L, error.data(), error.size());
    return 2;
  }
  return 1;
}

int host_json_encode(lua_State *L) {
  Json::Value value;
  std::unordered_set<const void *> seen;
  std::string error;
  if (!lua_to_json(L, 1, value, 0, seen, error)) {
    lua_pushnil(L);
    lua_pushlstring(L, error.data(), error.size());
    return 2;
  }
  const std::string text = json_util::dump(value);
  lua_pushlstring(L, text.data(), text.size());
  return 1;
}

int create_host_table(lua_State *L, const std::string &plugin_id) {
  lua_newtable(L);

  lua_newtable(L);
  push_log_function(L, plugin_id, "debug");
  lua_setfield(L, -2, "debug");
  push_log_function(L, plugin_id, "info");
  lua_setfield(L, -2, "info");
  push_log_function(L, plugin_id, "warn");
  lua_setfield(L, -2, "warn");
  push_log_function(L, plugin_id, "error");
  lua_setfield(L, -2, "error");
  lua_setfield(L, -2, "log");

  lua_newtable(L);
  lua_pushcfunction(L, host_time_now_ms);
  lua_setfield(L, -2, "now_ms");
  lua_pushcfunction(L, host_time_monotonic_ms);
  lua_setfield(L, -2, "monotonic_ms");
  lua_setfield(L, -2, "time");

  lua_newtable(L);
  lua_pushcfunction(L, host_json_decode);
  lua_setfield(L, -2, "decode");
  lua_pushcfunction(L, host_json_encode);
  lua_setfield(L, -2, "encode");
  lua_setfield(L, -2, "json");

  return luaL_ref(L, LUA_REGISTRYINDEX);
}

struct ExecutorState {
  std::atomic<bool> alive{true};
};

class Executor final : public PluginExecutor {
public:
  explicit Executor(std::shared_ptr<ExecutorState> state)
      : state_(std::move(state)) {}

  bool alive() const noexcept override {
    return state_->alive.load(std::memory_order_relaxed);
  }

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
    std::unique_lock<std::mutex> lock(mutex_);
    cv_.wait(lock, [this]() { return setup_done_; });
  }

  Status commit() {
    std::unique_lock<std::mutex> lock(mutex_);
    if (finished_ || !setup_ok_) {
      return Status::failure(Error::make(
          ErrorCode::Internal,
          setup_error_.empty() ? "plugin setup failed" : setup_error_));
    }
    command_ = Command::Commit;
    cv_.notify_all();
    cv_.wait(lock, [this]() { return commit_done_ || finished_; });
    if (commit_done_ && commit_ok_) {
      return Status::success();
    }
    return Status::failure(Error::make(
        ErrorCode::Internal,
        commit_error_.empty() ? "plugin commit failed" : commit_error_));
  }

  void request_close() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!finished_) {
        command_ = Command::Close;
      }
    }
    cv_.notify_all();
  }

  void join() {
    if (thread_.joinable()) {
      thread_.join();
    }
  }

  bool setup_ok() {
    std::lock_guard<std::mutex> lock(mutex_);
    return setup_ok_;
  }

  std::string error() {
    std::lock_guard<std::mutex> lock(mutex_);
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
  enum class Command { None, Commit, Close };

  PluginModuleContext context() const {
    return PluginModuleContext{spec_.id, spec_.directory, lua_, host_table_ref_,
                               executor_};
  }

  void thread_main() {
    const bool ok = run_setup();
    {
      std::lock_guard<std::mutex> lock(mutex_);
      setup_ok_ = ok;
      setup_done_ = true;
    }
    cv_.notify_all();
    if (!ok) {
      std::lock_guard<std::mutex> lock(mutex_);
      finished_ = true;
      cv_.notify_all();
      return;
    }

    for (;;) {
      Command command = Command::None;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock,
                 [this]() { return command_ != Command::None || finished_; });
        if (finished_) {
          return;
        }
        command = command_;
        command_ = Command::None;
      }

      if (command == Command::Commit) {
        const bool committed = run_commit();
        {
          std::lock_guard<std::mutex> lock(mutex_);
          commit_ok_ = committed;
          commit_done_ = true;
          if (!committed) {
            finished_ = true;
          }
        }
        cv_.notify_all();
        if (!committed) {
          return;
        }
      } else if (command == Command::Close) {
        run_close();
        {
          std::lock_guard<std::mutex> lock(mutex_);
          finished_ = true;
        }
        cv_.notify_all();
        return;
      }
    }
  }

  bool run_setup() {
    lua_ = luaL_newstate();
    if (lua_ == nullptr) {
      setup_error_ = "无法创建 Lua state";
      cleanup_lua();
      return false;
    }
    open_sandbox(lua_);
    host_table_ref_ = create_host_table(lua_, spec_.id);

    const PluginModuleContext ctx = context();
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
        cleanup_lua();
        return false;
      }
    }

    std::string error;
    if (!load_entry(error)) {
      setup_error_ = error;
      discard_modules(ctx, modules_.size());
      cleanup_lua();
      return false;
    }
    if (!run_setup_coroutine(error)) {
      setup_error_ = error;
      discard_modules(ctx, modules_.size());
      cleanup_lua();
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
    int status = luaL_loadbufferx(lua_, source.data(), source.size(),
                                  chunk_name.c_str(), "t");
    if (status != LUA_OK) {
      error = "加载入口失败: " + take_lua_error(lua_);
      return false;
    }
    status = lua_pcall(lua_, 0, 0, 0);
    if (status != LUA_OK) {
      error = "执行入口失败: " + take_lua_error(lua_);
      return false;
    }
    lua_getglobal(lua_, "setup");
    if (!lua_isfunction(lua_, -1)) {
      lua_pop(lua_, 1);
      error = "入口没有定义 setup(host, settings)";
      return false;
    }
    lua_pop(lua_, 1);
    return true;
  }

  bool run_setup_coroutine(std::string &error) {
    const int stack_top = lua_gettop(lua_);
    lua_State *co = lua_newthread(lua_);
    const int co_ref = luaL_ref(lua_, LUA_REGISTRYINDEX);

    lua_getglobal(lua_, "setup");
    lua_xmove(lua_, co, 1);
    lua_rawgeti(lua_, LUA_REGISTRYINDEX, host_table_ref_);
    lua_xmove(lua_, co, 1);
    if (!push_json(lua_, spec_.settings, 0, error)) {
      lua_settop(lua_, stack_top);
      luaL_unref(lua_, LUA_REGISTRYINDEX, co_ref);
      return false;
    }
    lua_xmove(lua_, co, 1);

    int result_count = 0;
    const int status = lua_resume(co, nullptr, 2, &result_count);
    if (status == LUA_YIELD) {
      error = "setup 尝试挂起；本阶段 host.http 尚未提供";
      lua_settop(lua_, stack_top);
      luaL_unref(lua_, LUA_REGISTRYINDEX, co_ref);
      return false;
    }
    if (status != LUA_OK) {
      const char *message = lua_tostring(co, -1);
      const std::string base =
          message != nullptr ? message : "unknown Lua error";
      luaL_traceback(co, co, base.c_str(), 1);
      error = "setup 失败: " + take_lua_error(co);
      lua_settop(lua_, stack_top);
      luaL_unref(lua_, LUA_REGISTRYINDEX, co_ref);
      return false;
    }

    if (result_count >= 1) {
      const int type = lua_type(co, 1);
      const bool false_result =
          type == LUA_TNIL ||
          (type == LUA_TBOOLEAN && lua_toboolean(co, 1) == 0);
      if (false_result) {
        std::string message = "setup 返回 false";
        if (result_count >= 2 && lua_type(co, 2) == LUA_TSTRING) {
          message = lua_tostring(co, 2);
        }
        error = "setup 失败: " + message;
        lua_settop(lua_, stack_top);
        luaL_unref(lua_, LUA_REGISTRYINDEX, co_ref);
        return false;
      }
    }

    lua_settop(co, 0);
    lua_settop(lua_, stack_top);
    luaL_unref(lua_, LUA_REGISTRYINDEX, co_ref);
    return true;
  }

  bool run_commit() {
    const PluginModuleContext ctx = context();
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
        cleanup_lua();
        return false;
      }
    }
    return true;
  }

  void run_close() {
    if (lua_ != nullptr) {
      lua_getglobal(lua_, "close");
      if (lua_isfunction(lua_, -1)) {
        if (lua_pcall(lua_, 0, 0, 0) != LUA_OK) {
          std::cerr << "[plugin:" << spec_.id
                    << "] [warn] close 失败: " << take_lua_error(lua_)
                    << "\n";
        }
      } else {
        lua_pop(lua_, 1);
      }
    }
    const PluginModuleContext ctx = context();
    discard_modules(ctx, modules_.size());
    cleanup_lua();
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
      executor_state_->alive.store(false, std::memory_order_relaxed);
    }
    if (lua_ != nullptr) {
      if (host_table_ref_ != LUA_NOREF) {
        luaL_unref(lua_, LUA_REGISTRYINDEX, host_table_ref_);
        host_table_ref_ = LUA_NOREF;
      }
      lua_close(lua_);
      lua_ = nullptr;
    }
  }

  PluginSpec spec_;
  std::vector<std::shared_ptr<PluginHostModule>> modules_;
  std::shared_ptr<ExecutorState> executor_state_;
  std::shared_ptr<Executor> executor_;

  std::thread thread_;
  std::mutex mutex_;
  std::condition_variable cv_;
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
  int host_table_ref_ = LUA_NOREF;
};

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
        options.strict ? !result.errors.empty()
                       : (scan.candidate_count > 0 && result.plugins.empty());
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
    runners.clear();
    for (auto it = options.modules.rbegin(); it != options.modules.rend(); ++it) {
      try {
        (*it)->close();
      } catch (...) {
      }
    }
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
