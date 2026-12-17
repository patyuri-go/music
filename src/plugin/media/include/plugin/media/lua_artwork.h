#ifndef PLUGIN_MEDIA_LUA_ARTWORK_H
#define PLUGIN_MEDIA_LUA_ARTWORK_H

#include "media/library.h"
#include "media/stream_resolve.h"
#include "plugin/media/lua_library.h"

#include <memory>
#include <string>

namespace musicd::plugin {

// Lua 媒体库的 ArtworkProvider 与 ArtworkBytes 实现。两个能力共享同一份
// 回调表、参数校验、错误标注与流元数据合并逻辑。
class LuaArtwork final : public media_library::ArtworkProvider,
                         public media_library::ArtworkBytes {
public:
  LuaArtwork(std::string library_id,
             std::shared_ptr<PluginExecutor> executor,
             LuaLibrary::CallbacksPtr callbacks);

  media_library::Result<media_library::ArtworkRef>
  get_artwork(const media_library::SourceRef &owner,
              const media_library::CallContext &ctx) override;

  media_library::Result<media_library::ResolvedStream>
  artwork_location(const media_library::ArtworkRef &ref,
                   media_library::StreamIntent intent,
                   const media_library::CallContext &ctx) override;

private:
  media_library::Error annotate(media_library::Error error) const;

  std::string library_id_;
  std::shared_ptr<PluginExecutor> executor_;
  LuaLibrary::CallbacksPtr callbacks_;
};

} // namespace musicd::plugin

#endif // PLUGIN_MEDIA_LUA_ARTWORK_H
