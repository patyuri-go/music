#ifndef PLUGIN_MEDIA_LUA_PLAYLIST_WRITER_H
#define PLUGIN_MEDIA_LUA_PLAYLIST_WRITER_H

#include "media/library.h"
#include "plugin/media/lua_library.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace musicd::plugin {

// Lua 媒体库的 PlaylistWriter 实现，复用共享 Lua ↔ 领域转换。
class LuaPlaylistWriter final : public media_library::PlaylistWriter {
public:
  LuaPlaylistWriter(std::string library_id,
                    std::shared_ptr<PluginExecutor> executor,
                    LuaLibrary::CallbacksPtr callbacks);

  media_library::Result<media_library::Playlist>
  create_playlist(const std::string &name, const std::string &description,
                  const media_library::CallContext &ctx) override;

  media_library::Result<media_library::Playlist>
  rename_playlist(const media_library::PlaylistRef &ref,
                  const std::string &name,
                  const media_library::CallContext &ctx) override;

  media_library::Result<media_library::Playlist>
  update_description(const media_library::PlaylistRef &ref,
                     const std::string &description,
                     const media_library::CallContext &ctx) override;

  media_library::Status delete_playlist(const media_library::PlaylistRef &ref,
                                        const media_library::CallContext &ctx)
      override;

  media_library::Result<media_library::Playlist>
  add_tracks(const media_library::PlaylistRef &ref,
             const std::vector<media_library::TrackRef> &tracks,
             std::optional<std::size_t> position,
             const media_library::CallContext &ctx) override;

  media_library::Result<media_library::Playlist>
  remove_tracks(const media_library::PlaylistRef &ref,
                const std::vector<std::size_t> &indices,
                const media_library::CallContext &ctx) override;

  media_library::Result<media_library::Playlist>
  move_track(const media_library::PlaylistRef &ref, std::size_t from,
             std::size_t to, const media_library::CallContext &ctx) override;

  media_library::Result<media_library::Playlist>
  clear_playlist(const media_library::PlaylistRef &ref,
                 const media_library::CallContext &ctx) override;

private:
  using CallbackMember = sol::main_protected_function LuaLibrary::Callbacks::*;

  media_library::Error annotate(media_library::Error error) const;

  std::optional<media_library::Error>
  invoke(CallbackMember callback, const char *method,
         std::function<int(sol::state_view)> push_args,
         std::optional<media_library::PlaylistRef> expected_ref,
         bool expect_bool, const media_library::CallContext &ctx,
         media_library::Playlist &playlist);

  std::string library_id_;
  std::shared_ptr<PluginExecutor> executor_;
  LuaLibrary::CallbacksPtr callbacks_;
};

} // namespace musicd::plugin

#endif // PLUGIN_MEDIA_LUA_PLAYLIST_WRITER_H
