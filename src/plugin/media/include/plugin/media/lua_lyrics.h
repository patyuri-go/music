#ifndef PLUGIN_MEDIA_LUA_LYRICS_H
#define PLUGIN_MEDIA_LUA_LYRICS_H

#include "media/library.h"
#include "plugin/media/lua_library.h"

#include <memory>
#include <string>

namespace musicd::plugin {

class LuaLyrics final : public media_library::LyricsProvider {
public:
  LuaLyrics(std::string library_id, std::shared_ptr<PluginExecutor> executor,
            LuaLibrary::CallbacksPtr callbacks);

  media_library::Result<media_library::Lyrics>
  get_lyrics(const media_library::TrackRef &ref,
             const media_library::CallContext &ctx) override;

private:
  media_library::Error annotate(media_library::Error error) const;

  std::string library_id_;
  std::shared_ptr<PluginExecutor> executor_;
  LuaLibrary::CallbacksPtr callbacks_;
};

} // namespace musicd::plugin

#endif // PLUGIN_MEDIA_LUA_LYRICS_H
