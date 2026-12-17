#ifndef PLUGIN_MEDIA_LUA_STREAM_RESOLVER_H
#define PLUGIN_MEDIA_LUA_STREAM_RESOLVER_H

#include "media/library.h"
#include "media/stream_resolve.h"
#include "plugin/media/lua_library.h"

#include <memory>
#include <string>

namespace musicd::plugin {

// Lua 媒体库的 StreamResolver 实现。回调参数与返回值转换、reader 所有权
// 转移都集中在这里；协程调度与取消由 PluginExecutor 提供。
class LuaStreamResolver final : public media_library::StreamResolver {
public:
  LuaStreamResolver(std::string library_id,
                    std::shared_ptr<PluginExecutor> executor,
                    LuaLibrary::CallbacksPtr callbacks);

  media_library::Result<media_library::ResolvedStream>
  resolve_playback(const media_library::TrackRef &ref,
                   media_library::StreamIntent intent,
                   const media_library::CallContext &ctx) override;

private:
  media_library::Error annotate(media_library::Error error) const;

  std::string library_id_;
  std::shared_ptr<PluginExecutor> executor_;
  LuaLibrary::CallbacksPtr callbacks_;
};

} // namespace musicd::plugin

#endif // PLUGIN_MEDIA_LUA_STREAM_RESOLVER_H
