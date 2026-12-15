#ifndef PLUGIN_MEDIA_LUA_LIBRARY_H
#define PLUGIN_MEDIA_LUA_LIBRARY_H

#include "media/domain.h"
#include "media/library.h"
#include "plugin/plugin_host.h"

#include <memory>
#include <string>
#include <vector>

namespace musicd::plugin {

// 一个由 Lua 插件注册的媒体库。当前阶段只负责身份/能力声明与 CatalogReader
// 壳；真正的 Lua 回调调用留到下一步。
class LuaCatalogReader;

class LuaLibrary final : public media_library::Library {
public:
  // Lua registry 中的函数引用。-1 表示未设置。
  struct Callbacks {
    int get_tracks = -1;
    int get_album = -1;
    int get_artist = -1;
    int list_album_tracks = -1;
    int list_artist_albums = -1;
  };
  // 库与 reader 共享同一份引用，discard 时一处失效即可。
  using CallbacksPtr = std::shared_ptr<Callbacks>;

  LuaLibrary(std::string library_id, std::string display_name,
             media_library::CapabilitySet capabilities,
             std::shared_ptr<PluginExecutor> executor, CallbacksPtr callbacks);
  ~LuaLibrary() override = default;

  media_library::LibraryIdentity identity() const override;
  media_library::CapabilitySet capabilities() const override;
  void close() noexcept override;

  // 只能在插件 runner 线程、lua_State 仍然有效时调用。释放后所有回调
  // 引用变为 -1；库对象本身可能仍被 registry 持有。
  void release_callbacks(lua_State *lua);

private:
  std::string library_id_;
  std::string display_name_;
  media_library::CapabilitySet capabilities_;
  std::shared_ptr<PluginExecutor> executor_;
  CallbacksPtr callbacks_;
  std::shared_ptr<LuaCatalogReader> reader_;
};

class LuaCatalogReader final : public media_library::CatalogReader {
public:
  LuaCatalogReader(std::shared_ptr<PluginExecutor> executor,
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
  std::shared_ptr<PluginExecutor> executor_;
  LuaLibrary::CallbacksPtr callbacks_;
};

} // namespace musicd::plugin

#endif // PLUGIN_MEDIA_LUA_LIBRARY_H
