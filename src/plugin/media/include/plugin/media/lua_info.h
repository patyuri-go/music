#ifndef PLUGIN_MEDIA_LUA_INFO_H
#define PLUGIN_MEDIA_LUA_INFO_H

#include "media/library.h"
#include "plugin/media/lua_library.h"

#include <memory>
#include <string>

namespace musicd::plugin {

class LuaInfo final : public media_library::InfoProvider {
public:
  LuaInfo(std::string library_id, std::shared_ptr<PluginExecutor> executor,
          LuaLibrary::CallbacksPtr callbacks);

  media_library::Result<media_library::AlbumInfo>
  get_album_info(const media_library::AlbumRef &ref,
                 const media_library::CallContext &ctx) override;

  media_library::Result<media_library::ArtistInfo>
  get_artist_info(const media_library::SourceRef &ref,
                  const media_library::CallContext &ctx) override;

private:
  media_library::Error annotate(media_library::Error error) const;

  std::string library_id_;
  std::shared_ptr<PluginExecutor> executor_;
  LuaLibrary::CallbacksPtr callbacks_;
};

} // namespace musicd::plugin

#endif // PLUGIN_MEDIA_LUA_INFO_H
