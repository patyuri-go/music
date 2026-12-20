#include "plugin/media/lua_library.h"

#include "plugin/media/lua_artwork.h"
#include "plugin/media/lua_catalog_reader.h"
#include "plugin/media/lua_info.h"
#include "plugin/media/lua_lyrics.h"
#include "plugin/media/lua_playlist_reader.h"
#include "plugin/media/lua_playlist_writer.h"
#include "plugin/media/lua_searcher.h"
#include "plugin/media/lua_stream_resolver.h"

#include <utility>

namespace musicd::plugin {

LuaLibrary::LuaLibrary(std::string library_id, std::string display_name,
                       media_library::CapabilitySet capabilities,
                       std::shared_ptr<PluginExecutor> executor,
                       CallbacksPtr callbacks)
    : library_id_(std::move(library_id)),
      display_name_(std::move(display_name)),
      capabilities_(std::move(capabilities)), executor_(std::move(executor)),
      callbacks_(std::move(callbacks)) {
  if (capabilities_.supports(media_library::CapabilityId::CatalogRead)) {
    reader_ = std::make_shared<LuaCatalogReader>(library_id_, executor_,
                                                 callbacks_);
    register_capability<media_library::CatalogReader>(reader_);
  }
  if (capabilities_.supports(media_library::CapabilityId::PlaylistRead)) {
    playlist_reader_ = std::make_shared<LuaPlaylistReader>(
        library_id_, executor_, callbacks_);
    register_capability<media_library::PlaylistReader>(playlist_reader_);
  }
  if (capabilities_.supports(media_library::CapabilityId::PlaylistWrite)) {
    playlist_writer_ = std::make_shared<LuaPlaylistWriter>(library_id_,
                                                           executor_,
                                                           callbacks_);
    register_capability<media_library::PlaylistWriter>(playlist_writer_);
  }
  if (capabilities_.supports(media_library::CapabilityId::StreamResolve)) {
    stream_resolver_ = std::make_shared<LuaStreamResolver>(
        library_id_, executor_, callbacks_);
    register_capability<media_library::StreamResolver>(stream_resolver_);
  }
  if (capabilities_.supports(media_library::CapabilityId::ArtworkRead)) {
    artwork_ = std::make_shared<LuaArtwork>(library_id_, executor_, callbacks_);
    register_capability<media_library::ArtworkProvider>(artwork_);
    register_capability<media_library::ArtworkBytes>(artwork_);
  }
  if (capabilities_.supports(media_library::CapabilityId::LyricsRead)) {
    lyrics_ = std::make_shared<LuaLyrics>(library_id_, executor_, callbacks_);
    register_capability<media_library::LyricsProvider>(lyrics_);
  }
  if (capabilities_.supports(media_library::CapabilityId::InfoRead)) {
    info_ = std::make_shared<LuaInfo>(library_id_, executor_, callbacks_);
    register_capability<media_library::InfoProvider>(info_);
  }
  if (capabilities_.supports(media_library::CapabilityId::Search)) {
    search_ = std::make_shared<LuaSearcher>(library_id_, executor_, callbacks_);
    register_capability<media_library::Searcher>(search_);
  }
}

media_library::LibraryIdentity LuaLibrary::identity() const {
  return media_library::LibraryIdentity{library_id_, display_name_, "lua"};
}

media_library::CapabilitySet LuaLibrary::capabilities() const {
  return capabilities_;
}

void LuaLibrary::close() noexcept {
  // 生命周期由 PluginHost 统一管理；这里不碰 Lua state。
}

void LuaLibrary::release_callbacks() {
  if (!callbacks_) {
    return;
  }
  callbacks_->get_tracks = sol::main_protected_function();
  callbacks_->get_album = sol::main_protected_function();
  callbacks_->get_artist = sol::main_protected_function();
  callbacks_->list_album_tracks = sol::main_protected_function();
  callbacks_->list_artist_albums = sol::main_protected_function();
  callbacks_->list_playlists = sol::main_protected_function();
  callbacks_->get_playlist = sol::main_protected_function();
  callbacks_->resolve_playback = sol::main_protected_function();
  callbacks_->get_artwork = sol::main_protected_function();
  callbacks_->artwork_location = sol::main_protected_function();
  callbacks_->get_lyrics = sol::main_protected_function();
  callbacks_->get_album_info = sol::main_protected_function();
  callbacks_->get_artist_info = sol::main_protected_function();
  callbacks_->search = sol::main_protected_function();
  callbacks_->create_playlist = sol::main_protected_function();
  callbacks_->rename_playlist = sol::main_protected_function();
  callbacks_->update_description = sol::main_protected_function();
  callbacks_->delete_playlist = sol::main_protected_function();
  callbacks_->add_tracks = sol::main_protected_function();
  callbacks_->remove_tracks = sol::main_protected_function();
  callbacks_->move_track = sol::main_protected_function();
  callbacks_->clear_playlist = sol::main_protected_function();
}

} // namespace musicd::plugin
