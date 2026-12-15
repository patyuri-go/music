#ifndef PLUGIN_PLUGIN_HOST_H
#define PLUGIN_PLUGIN_HOST_H

#include "core/error.h"

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

// Lua C API 的前向声明。宿主核心不把 Lua 头文件暴露给使用方；
// 需要操作 Lua 状态的扩展模块由 plugin_media 之类的独立组件提供。
struct lua_State;

namespace musicd::plugin {

// runner 线程的最小句柄。扩展模块可以把 Lua 回调与这个句柄绑定，
// 用来判断插件是否仍然存活；后续需要把调用投递回 runner 线程时，
// 在这里增加 post()，不要直接跨线程操作 lua_State。
class PluginExecutor {
public:
  virtual ~PluginExecutor() = default;
  virtual bool alive() const noexcept = 0;
};

// 单个插件的扩展上下文。install/commit/discard 都在该插件的 runner
// 线程上调用，因此模块可以安全地读写 ctx.lua。
struct PluginModuleContext {
  std::string plugin_id;                  // manifest.id
  std::filesystem::path directory;        // 插件目录
  lua_State *lua = nullptr;               // 插件自己的 Lua 状态
  int host_table_ref = -1;                // host 表在 Lua registry 中的引用
  std::shared_ptr<PluginExecutor> executor;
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
