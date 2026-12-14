#ifndef PLUGIN_PLUGIN_HOST_H
#define PLUGIN_PLUGIN_HOST_H

#include "core/error.h"
#include "runtime/media_runtime.h"

#include <filesystem>
#include <string>
#include <vector>

namespace musicd::plugin {

// 插件加载参数。
struct PluginHostOptions {
  // 插件根目录。空路径表示不加载任何插件。
  std::filesystem::path plugins_dir;
  // true 时任一插件失败都视为启动失败；false 时跳过失败插件继续。
  bool strict = false;
};

// 一次加载的结果。
//
// libraries 是插件通过 host.register_library 自注册、由宿主构造好的库，
// 交给 MediaRuntime 按 LibrarySetup 的通用路径注册。
struct LoadResult {
  std::vector<media_library::LibrarySetup> libraries;
  // 成功加载的插件（manifest.id），用于日志与诊断。
  std::vector<std::string> loaded_plugins;
  // 被跳过或导致失败的插件及原因；strict=false 时仍返回已加载部分。
  std::vector<std::string> errors;
};

// 扫描插件目录、执行 setup、收集注册结果。
//
// 这是 Lua 宿主的上边界：PluginHost 不依赖 MediaRuntime 的内部状态，
// 只产出 LibrarySetup。Lua 运行时、沙箱、runner 线程都在实现内部，
// 不向调用方暴露。
class PluginHost {
public:
  explicit PluginHost(PluginHostOptions options);
  ~PluginHost();

  PluginHost(const PluginHost &) = delete;
  PluginHost &operator=(const PluginHost &) = delete;

  // 加载全部插件。
  //
  // strict=false 时单个插件失败只记入 errors；strict=true 时返回失败。
  // 返回的库按插件扫描顺序排列，调用方负责追加到 MediaRuntimeOptions。
  musicd::Result<LoadResult> load_all();

  // 调用插件的 close()、停止 runner 线程。可重复调用。
  void close() noexcept;

private:
  PluginHostOptions options_;
};

} // namespace musicd::plugin

#endif // PLUGIN_PLUGIN_HOST_H
