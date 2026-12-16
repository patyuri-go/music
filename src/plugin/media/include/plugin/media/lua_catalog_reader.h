#ifndef PLUGIN_MEDIA_LUA_CATALOG_READER_H
#define PLUGIN_MEDIA_LUA_CATALOG_READER_H

#include "media/domain.h"
#include "media/library.h"
#include "plugin/media/lua_library.h"

#include <memory>
#include <string>
#include <vector>

namespace musicd::plugin {

// Lua 媒体库的 CatalogReader 实现。所有 C++ 领域类型与 Lua 表之间的转换
// 都集中在这里；PluginExecutor 只负责通用协程调度。
class LuaCatalogReader final : public media_library::CatalogReader {
public:
  LuaCatalogReader(std::string library_id,
                   std::shared_ptr<PluginExecutor> executor,
                   LuaLibrary::CallbacksPtr callbacks);

  media_library::Result<std::vector<media_library::TrackBatchItem>>
  get_tracks(const std::vector<media_library::TrackRef> &refs,
             const media_library::CallContext &ctx) override;

  media_library::Result<media_library::Album>
  get_album(const media_library::AlbumRef &ref,
            const media_library::CallContext &ctx) override;

  media_library::Result<media_library::Artist>
  get_artist(const media_library::ArtistRef &ref,
             const media_library::CallContext &ctx) override;

  media_library::Result<media_library::Page<media_library::Track>>
  list_album_tracks(const media_library::AlbumRef &ref,
                    const media_library::PageRequest &page,
                    const media_library::CallContext &ctx) override;

  media_library::Result<media_library::Page<media_library::Album>>
  list_artist_albums(const media_library::ArtistRef &ref,
                     const media_library::PageRequest &page,
                     const media_library::CallContext &ctx) override;

private:
  media_library::Error annotate(media_library::Error error) const;

  std::string library_id_;
  std::shared_ptr<PluginExecutor> executor_;
  LuaLibrary::CallbacksPtr callbacks_;
};

} // namespace musicd::plugin

#endif // PLUGIN_MEDIA_LUA_CATALOG_READER_H
