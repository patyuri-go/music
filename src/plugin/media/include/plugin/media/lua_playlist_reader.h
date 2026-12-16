#ifndef PLUGIN_MEDIA_LUA_PLAYLIST_READER_H
#define PLUGIN_MEDIA_LUA_PLAYLIST_READER_H

#include "media/library.h"
#include "plugin/media/lua_library.h"

#include <memory>
#include <string>

namespace musicd::plugin {

// Lua 媒体库的 PlaylistReader 实现，复用共享 Lua ↔ 领域转换。
class LuaPlaylistReader final : public media_library::PlaylistReader {
public:
  LuaPlaylistReader(std::string library_id,
                    std::shared_ptr<PluginExecutor> executor,
                    LuaLibrary::CallbacksPtr callbacks);

  media_library::Result<media_library::Page<media_library::Playlist>>
  list_playlists(const media_library::PageRequest &page,
                 const media_library::CallContext &ctx) override;

  media_library::Result<media_library::Playlist>
  get_playlist(const media_library::PlaylistRef &ref,
               const media_library::CallContext &ctx) override;

private:
  media_library::Error annotate(media_library::Error error) const;

  std::string library_id_;
  std::shared_ptr<PluginExecutor> executor_;
  LuaLibrary::CallbacksPtr callbacks_;
};

} // namespace musicd::plugin

#endif // PLUGIN_MEDIA_LUA_PLAYLIST_READER_H
