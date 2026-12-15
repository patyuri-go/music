#include "plugin/media/lua_library.h"

#include <lua.hpp>

#include <utility>

namespace musicd::plugin {
namespace {

media_library::Error unsupported(const char *method) {
  return media_library::Error::make(
      media_library::ErrorCode::Unsupported,
      std::string("Lua 媒体库的 ") + method + " 尚未实现");
}

} // namespace

LuaLibrary::LuaLibrary(std::string library_id, std::string display_name,
                       media_library::CapabilitySet capabilities,
                       std::shared_ptr<PluginExecutor> executor,
                       CallbacksPtr callbacks)
    : library_id_(std::move(library_id)),
      display_name_(std::move(display_name)),
      capabilities_(std::move(capabilities)), executor_(std::move(executor)),
      callbacks_(std::move(callbacks)) {
  if (capabilities_.supports(media_library::CapabilityId::CatalogRead)) {
    reader_ = std::make_shared<LuaCatalogReader>(executor_, callbacks_);
    register_capability<media_library::CatalogReader>(reader_);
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

void LuaLibrary::release_callbacks(lua_State *lua) {
  if (lua == nullptr || !callbacks_) {
    return;
  }
  int *refs[] = {&callbacks_->get_tracks, &callbacks_->get_album,
                 &callbacks_->get_artist, &callbacks_->list_album_tracks,
                 &callbacks_->list_artist_albums};
  for (int *ref : refs) {
    if (*ref >= 0) {
      luaL_unref(lua, LUA_REGISTRYINDEX, *ref);
      *ref = -1;
    }
  }
}

LuaCatalogReader::LuaCatalogReader(std::shared_ptr<PluginExecutor> executor,
                                   LuaLibrary::CallbacksPtr callbacks)
    : executor_(std::move(executor)), callbacks_(std::move(callbacks)) {}

media_library::Result<std::vector<media_library::TrackBatchItem>>
LuaCatalogReader::get_tracks(
    const std::vector<media_library::TrackRef> &, const media_library::CallContext &) {
  return media_library::Result<std::vector<media_library::TrackBatchItem>>::
      failure(unsupported("get_tracks"));
}

media_library::Result<media_library::Album>
LuaCatalogReader::get_album(const media_library::AlbumRef &,
                            const media_library::CallContext &) {
  return media_library::Result<media_library::Album>::failure(
      unsupported("get_album"));
}

media_library::Result<media_library::Artist>
LuaCatalogReader::get_artist(const media_library::ArtistRef &,
                             const media_library::CallContext &) {
  return media_library::Result<media_library::Artist>::failure(
      unsupported("get_artist"));
}

media_library::Result<media_library::Page<media_library::Track>>
LuaCatalogReader::list_album_tracks(const media_library::AlbumRef &,
                                    const media_library::PageRequest &,
                                    const media_library::CallContext &) {
  return media_library::Result<media_library::Page<media_library::Track>>::
      failure(unsupported("list_album_tracks"));
}

media_library::Result<media_library::Page<media_library::Album>>
LuaCatalogReader::list_artist_albums(const media_library::ArtistRef &,
                                     const media_library::PageRequest &,
                                     const media_library::CallContext &) {
  return media_library::Result<media_library::Page<media_library::Album>>::
      failure(unsupported("list_artist_albums"));
}

} // namespace musicd::plugin
