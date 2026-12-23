#ifndef PLUGIN_PLUGIN_HOST_H
#define PLUGIN_PLUGIN_HOST_H

#include "core/error.h"
#include "core/request_cancel.h"

#include <json/json.h>
#include <sol/sol.hpp>

#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace musicd::plugin {

// settings.json 的最大读写字节数（初始加载与 host.settings 共用）。
inline constexpr std::size_t kMaxSettingsBytes = 1024 * 1024;

// 一次异步等待。核心只关心“是否就绪 / 如何把结果压栈 / 如何取消”，
// 具体请求类型（HTTP、未来的其他 IO）由扩展模块实现。
//
// 线程约定：
// - ready()/cancel() 可能被 runner 线程与工作线程同时调用，必须线程安全；
// - cancel() 返回后 ready() 必须为 true，并且如果取消发生在 await 之后，
//   实现应调用 executor->post() 唤醒调度器；
// - push_results() 只在 runner 线程、ready() 为 true 时调用，负责把
//   await 的返回值压入协程栈并返回压栈数量。
class PluginAwaitable {
public:
  virtual ~PluginAwaitable() = default;
  virtual bool ready() const noexcept = 0;
  virtual int push_results(sol::state_view co) = 0;
  virtual void cancel() noexcept = 0;
};

// 通用 Lua 调用结果。核心不关心具体能力，只区分调用成功、调用方已放弃
// 和脚本/结果转换失败。
enum class LuaCallStatus { Ok, Stopped, Error };

// runner 线程的句柄。扩展模块跨线程操作 Lua 时只能通过这里：
// post() 把任务投递回 runner 线程，track()/await() 只能在 runner 线程的
// Lua C 函数内使用；工作线程永远不直接接触 lua_State。
class PluginExecutor {
public:
  virtual ~PluginExecutor() = default;
  virtual bool alive() const noexcept = 0;

  // 把任务投递到 runner 线程；插件已关闭/销毁时返回 false。
  // 任务执行后调度器会重新检查所有等待中的 awaitable。
  virtual bool post(std::function<void()> task) = 0;

  // 登记到当前宿主→Lua 调用。该调用结束时，仍未就绪的 awaitable 会被取消。
  // 当前没有正在执行的调用时（例如模块 commit），awaitable 会被立即取消。
  virtual void track(std::shared_ptr<PluginAwaitable> awaitable) = 0;

  // 登记到当前宿主→Lua 调用协程的结束清理。协程结束（正常返回、出错、
  // 取消或关闭）时执行；当前没有正在执行的协程时立即执行。
  virtual void bind_coroutine_cleanup(std::function<void()> cleanup) = 0;

  // 只能在 runner 线程、当前调用的 Lua C 函数内调用：
  // - 已就绪：压入结果并返回压栈数量；
  // - 未就绪：登记为当前等待对象并挂起协程（内部 lua_yield，不返回）。
  virtual int await(std::shared_ptr<PluginAwaitable> awaitable) = 0;

  // 在 runner 线程上创建独立后台 Lua 协程，立即入队并返回取消句柄。
  // 只允许在当前插件运行期协程（action/后台协程/媒体回调）内调用。
  // origin 用于在调用方 Lua 状态中创建返回的取消句柄。
  virtual bool spawn_background(
      sol::state_view origin, sol::object fn, sol::object &handle,
      std::string &error_code, std::string &error_message) = 0;

  // 在 runner 线程上以独立协程调用一个 Lua 函数，并同步等待调用结束。
  // 回调内可以正常使用 await()，多个 call_lua 调用可交错挂起。
  //
  // - push_call：在 runner 线程、协程栈上执行，先压入函数再压入参数，
  //   返回参数个数；返回负数表示无法构造调用。
  // - read_results：调用结束后在同一协程栈上执行，result_count 为返回值
  //   个数；返回 false 表示结果非法，error 写入原因。
  // - cancel：取消令牌；为空表示不可取消。取消到达时本函数立即返回 Stopped，
  //   且 runner 在 finalize 时跳过 read_results。
  //
  // 返回 Stopped 表示调用方已放弃或插件已关闭；此时结果不可用。
  // 调用方不能在 runner 线程上调用本函数（会等待自己）。
  virtual LuaCallStatus call_lua(
      const std::function<int(sol::state_view)> &push_call,
      const std::function<bool(sol::state_view, int, std::string &)>
          &read_results,
      std::shared_ptr<RequestCancel> cancel, std::string &error) = 0;
};

// 单个插件的扩展上下文。install/commit/discard 都在该插件的 runner
// 线程上调用，因此模块可以安全地读写 ctx.lua。
struct PluginModuleContext {
  PluginModuleContext(std::string plugin_id_, std::filesystem::path directory_,
                      sol::state_view lua_, sol::table host_table_,
                      std::shared_ptr<PluginExecutor> executor_,
                      Json::Value settings_ = Json::Value(Json::objectValue))
      : plugin_id(std::move(plugin_id_)), directory(std::move(directory_)),
        lua(std::move(lua_)), host_table(std::move(host_table_)),
        executor(std::move(executor_)), settings(std::move(settings_)) {}

  std::string plugin_id;                  // manifest.id
  std::filesystem::path directory;        // 插件目录
  sol::state_view lua;                    // 插件自己的 Lua 状态
  sol::table host_table;                  // 传给 setup 的 host 表
  std::shared_ptr<PluginExecutor> executor;
  // 扫描阶段读到的初始 settings.json 副本（缺失为 {}），与 setup 参数同源。
  Json::Value settings;
};

// 宿主扩展点。核心只负责生命周期；媒体库、HTTP 等能力由模块注入。
//
// - install：setup 之前调用，向 host 表注入函数或初始化插件级状态。
// - commit：setup 成功后按扫描顺序调用；失败视为该插件加载失败。
// - discard：setup 失败、commit 失败或宿主关闭时调用，用于释放插件级状态。
// - close：宿主关闭时对每个模块调用一次，用于释放模块级资源。
class PluginHostModule {
public:
  virtual ~PluginHostModule() = default;

  virtual Status install(const PluginModuleContext &ctx) = 0;
  virtual Status commit(const PluginModuleContext &ctx) = 0;
  virtual void discard(const PluginModuleContext &ctx) noexcept = 0;
  virtual void close() noexcept = 0;
};

// 插件加载参数。
struct PluginHostOptions {
  // 插件根目录。空路径表示不加载任何插件。
  std::filesystem::path plugins_dir;
  // true 时任一插件失败都视为启动失败；false 时跳过失败插件继续。
  bool strict = false;
  // 非 strict 时，是否把“所有候选插件都失败”视为致命错误。
  // 默认 true 保持宿主原有语义；主程序可设为 false 以允许无插件启动。
  bool fail_if_all_failed = true;
  // 扩展模块。按声明顺序调用 install/commit；discard 按相反顺序调用。
  std::vector<std::shared_ptr<PluginHostModule>> modules;
};

// 一个成功加载的插件。
struct LoadedPlugin {
  std::string id;                  // manifest.id
  std::filesystem::path directory; // 插件目录，用于诊断
};

// 一次加载的结果。只描述“加载了什么”，不描述“注册了什么”。
struct LoadResult {
  std::vector<LoadedPlugin> plugins;
  // 被跳过或导致失败的插件及原因；strict=false 时仍返回已加载部分。
  std::vector<std::string> errors;
};

// 扫描插件目录、执行 setup、驱动扩展模块。
//
// 这是 Lua 宿主的上边界：PluginHost 不依赖 MediaRuntime 或媒体库类型。
// Lua 运行时、沙箱、runner 线程都在实现内部，不向调用方暴露。
class PluginHost {
public:
  explicit PluginHost(PluginHostOptions options);
  ~PluginHost();

  PluginHost(const PluginHost &) = delete;
  PluginHost &operator=(const PluginHost &) = delete;

  // 加载全部插件。
  //
  // strict=false 时单个插件失败只记入 errors；strict=true 时返回失败。
  // 各插件在独立 runner 线程中并行执行 setup；全部 setup 结束后按扫描
  // 顺序 commit，保证扩展模块看到的提交顺序与目录顺序一致。
  musicd::Result<LoadResult> load_all();

  // 调用插件的 close()、释放扩展模块、停止 runner 线程。可重复调用。
  void close() noexcept;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace musicd::plugin

#endif // PLUGIN_PLUGIN_HOST_H
