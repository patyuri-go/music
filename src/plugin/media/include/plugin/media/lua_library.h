#ifndef PLUGIN_MEDIA_LUA_LIBRARY_H
#define PLUGIN_MEDIA_LUA_LIBRARY_H

#include "media/domain.h"
#include "media/library.h"
#include "plugin/plugin_host.h"

#include <sol/sol.hpp>

#include <memory>
#include <string>
#include <vector>

namespace musicd::plugin {

// 一个由 Lua 插件注册的媒体库。负责身份/能力声明与回调生命周期；
// CatalogReader 的调用与类型转换在 lua_catalog_reader 中实现。
class LuaArtwork;
class LuaCatalogReader;
class LuaInfo;
class LuaLyrics;
class LuaPlaylistReader;
class LuaPlaylistWriter;
class LuaSearcher;
class LuaStreamResolver;

class LuaLibrary final : public media_library::Library {
public:
  // Lua 回调函数引用；默认构造表示未设置。
  // setup 运行在临时协程上；回调必须锚定主线程，否则 setup 协程
  // 释放后引用保存的 lua_State* 会悬空。
  struct Callbacks {
    sol::main_protected_function get_tracks;
    sol::main_protected_function get_album;
    sol::main_protected_function get_artist;
    sol::main_protected_function list_album_tracks;
    sol::main_protected_function list_artist_albums;
    sol::main_protected_function list_playlists;
    sol::main_protected_function get_playlist;
    sol::main_protected_function resolve_playback;
    sol::main_protected_function get_artwork;
    sol::main_protected_function artwork_location;
    sol::main_protected_function get_lyrics;
    sol::main_protected_function get_album_info;
    sol::main_protected_function get_artist_info;
    sol::main_protected_function search;
    sol::main_protected_function create_playlist;
    sol::main_protected_function rename_playlist;
    sol::main_protected_function update_description;
    sol::main_protected_function delete_playlist;
    sol::main_protected_function add_tracks;
    sol::main_protected_function remove_tracks;
    sol::main_protected_function move_track;
    sol::main_protected_function clear_playlist;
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

  // 只能在插件 runner 线程、Lua 状态仍然有效时调用。释放后所有回调
  // 失效；库对象本身可能仍被 registry 持有。
  void release_callbacks();

private:
  std::string library_id_;
  std::string display_name_;
  media_library::CapabilitySet capabilities_;
  std::shared_ptr<PluginExecutor> executor_;
  CallbacksPtr callbacks_;
  std::shared_ptr<LuaCatalogReader> reader_;
  std::shared_ptr<LuaPlaylistReader> playlist_reader_;
  std::shared_ptr<LuaStreamResolver> stream_resolver_;
  std::shared_ptr<LuaArtwork> artwork_;
  std::shared_ptr<LuaLyrics> lyrics_;
  std::shared_ptr<LuaInfo> info_;
  std::shared_ptr<LuaSearcher> search_;
  std::shared_ptr<LuaPlaylistWriter> playlist_writer_;
};

} // namespace musicd::plugin

#endif // PLUGIN_MEDIA_LUA_LIBRARY_H
