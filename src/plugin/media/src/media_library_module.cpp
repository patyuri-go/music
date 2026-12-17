#include "plugin/media/media_library_module.h"

#include <sol/sol.hpp>
#include <sol/utility/is_integer.hpp>

#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace musicd::plugin {
namespace {

constexpr const char *kCatalogRead = "catalog_read";
constexpr const char *kPlaylistRead = "playlist_read";
constexpr const char *kStreamResolve = "stream_resolve";
constexpr const char *kArtworkRead = "artwork_read";
constexpr const char *kLyricsRead = "lyrics_read";
constexpr const char *kInfoRead = "info_read";
constexpr const char *kSearch = "search";

constexpr const char *kCatalogFunctions[] = {
    "get_tracks", "get_album", "get_artist", "list_album_tracks",
    "list_artist_albums"};

constexpr const char *kPlaylistFunctions[] = {"list_playlists",
                                              "get_playlist"};
constexpr const char *kStreamFunctions[] = {"resolve_playback"};
constexpr const char *kArtworkFunctions[] = {"get_artwork",
                                             "artwork_location"};
constexpr const char *kLyricsFunctions[] = {"get_lyrics"};
constexpr const char *kInfoFunctions[] = {"get_album_info",
                                         "get_artist_info"};
constexpr const char *kSearchFunctions[] = {"search"};

// host.register_library 的失败返回值：nil, message。
sol::variadic_results register_error(lua_State *L, const std::string &message) {
  sol::variadic_results out;
  out.push_back(sol::object(L, sol::lua_nil));
  out.push_back(sol::make_object(L, message));
  return out;
}

} // namespace

MediaLibraryModule::MediaLibraryModule(
    std::shared_ptr<media_library::LibraryRegistry> registry)
    : registry_(std::move(registry)) {}

Status MediaLibraryModule::install(const PluginModuleContext &ctx) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (states_.count(ctx.plugin_id) != 0) {
    return Status::failure(media_library::Error::make(
        media_library::ErrorCode::Internal,
        "plugin state already exists: " + ctx.plugin_id));
  }

  auto state = std::make_unique<PluginState>();
  state->plugin_id = ctx.plugin_id;
  state->directory = ctx.directory;
  state->executor = ctx.executor;
  PluginState *raw = state.get();
  states_.emplace(ctx.plugin_id, std::move(state));

  sol::table host = ctx.host_table;
  if (!host.valid()) {
    states_.erase(ctx.plugin_id);
    return Status::failure(media_library::Error::make(
        media_library::ErrorCode::Internal, "host table is not a table"));
  }

  host["register_library"] =
      [raw](sol::this_state ts, sol::variadic_args args)
      -> sol::variadic_results {
    lua_State *L = ts.lua_state();
    if (raw == nullptr) {
      return register_error(L, "internal error: missing plugin state");
    }
    if (args.size() < 1) {
      return register_error(L, "register_library 需要一个表参数");
    }
    const sol::object arg0 = args[0];
    if (arg0.get_type() != sol::type::table) {
      return register_error(L, "register_library 需要一个表参数");
    }
    const sol::table spec = arg0.as<sol::table>();

    const sol::object id_obj = spec.get<sol::object>("id");
    if (id_obj.get_type() != sol::type::string) {
      return register_error(L, "register_library.id 必须是字符串");
    }
    const std::string library_id = id_obj.as<std::string>();
    if (library_id.empty()) {
      return register_error(L, "register_library.id 不能为空");
    }
    for (const auto &pending : raw->pending) {
      if (pending.library_id == library_id) {
        return register_error(L, "重复的库 id: " + library_id);
      }
    }

    std::string display_name = library_id;
    const sol::object display_obj = spec.get<sol::object>("display_name");
    if (display_obj.get_type() == sol::type::string) {
      display_name = display_obj.as<std::string>();
    } else if (display_obj.get_type() != sol::type::lua_nil) {
      return register_error(L, "register_library.display_name 必须是字符串");
    }

    int priority = 0;
    const sol::object priority_obj = spec.get<sol::object>("priority");
    if (sol::utility::is_integer(priority_obj)) {
      priority = static_cast<int>(priority_obj.as<lua_Integer>());
    } else if (priority_obj.get_type() != sol::type::lua_nil) {
      return register_error(L, "register_library.priority 必须是整数");
    }

    bool has_catalog_read = false;
    bool has_playlist_read = false;
    bool has_stream_resolve = false;
    bool has_artwork_read = false;
    bool has_lyrics_read = false;
    bool has_info_read = false;
    bool has_search = false;
    const sol::object caps_obj = spec.get<sol::object>("capabilities");
    if (caps_obj.get_type() == sol::type::lua_nil) {
      // 未声明能力：允许，稍后告警。
    } else if (caps_obj.get_type() != sol::type::table) {
      return register_error(L, "register_library.capabilities 必须是数组");
    } else {
      const sol::table caps = caps_obj.as<sol::table>();
      const lua_Integer count = static_cast<lua_Integer>(caps.size());
      for (lua_Integer i = 1; i <= count; ++i) {
        const sol::object item = caps.get<sol::object>(i);
        if (item.get_type() != sol::type::string) {
          return register_error(L, "capabilities 的元素必须是字符串");
        }
        const std::string capability = item.as<std::string>();
        if (capability == kCatalogRead) {
          has_catalog_read = true;
        } else if (capability == kPlaylistRead) {
          has_playlist_read = true;
        } else if (capability == kStreamResolve) {
          has_stream_resolve = true;
        } else if (capability == kArtworkRead) {
          has_artwork_read = true;
        } else if (capability == kLyricsRead) {
          has_lyrics_read = true;
        } else if (capability == kInfoRead) {
          has_info_read = true;
        } else if (capability == kSearch) {
          has_search = true;
        } else {
          return register_error(L, "未知能力 '" + capability + "'");
        }
      }
    }

    auto callbacks = std::make_shared<LuaLibrary::Callbacks>();
    if (has_catalog_read) {
      sol::main_protected_function *refs[] = {
          &callbacks->get_tracks, &callbacks->get_album,
          &callbacks->get_artist, &callbacks->list_album_tracks,
          &callbacks->list_artist_albums};
      for (std::size_t i = 0;
           i < sizeof(kCatalogFunctions) / sizeof(kCatalogFunctions[0]); ++i) {
        const sol::object fn = spec.get<sol::object>(kCatalogFunctions[i]);
        if (fn.get_type() != sol::type::function) {
          // 已存入的回调由 callbacks 析构时释放（此时 lua_State 仍有效）。
          return register_error(
              L, "能力 catalog_read 需要函数 " +
                     std::string(kCatalogFunctions[i]));
        }
        *refs[i] = sol::main_protected_function(fn);
      }
    }
    if (has_playlist_read) {
      sol::main_protected_function *refs[] = {&callbacks->list_playlists,
                                              &callbacks->get_playlist};
      for (std::size_t i = 0;
           i < sizeof(kPlaylistFunctions) / sizeof(kPlaylistFunctions[0]);
           ++i) {
        const sol::object fn = spec.get<sol::object>(kPlaylistFunctions[i]);
        if (fn.get_type() != sol::type::function) {
          return register_error(
              L, "能力 playlist_read 需要函数 " +
                     std::string(kPlaylistFunctions[i]));
        }
        *refs[i] = sol::main_protected_function(fn);
      }
    }
    if (has_stream_resolve) {
      sol::main_protected_function *refs[] = {&callbacks->resolve_playback};
      for (std::size_t i = 0;
           i < sizeof(kStreamFunctions) / sizeof(kStreamFunctions[0]);
           ++i) {
        const sol::object fn = spec.get<sol::object>(kStreamFunctions[i]);
        if (fn.get_type() != sol::type::function) {
          return register_error(
              L, "能力 stream_resolve 需要函数 " +
                     std::string(kStreamFunctions[i]));
        }
        *refs[i] = sol::main_protected_function(fn);
      }
    }
    if (has_artwork_read) {
      sol::main_protected_function *refs[] = {&callbacks->get_artwork,
                                              &callbacks->artwork_location};
      for (std::size_t i = 0;
           i < sizeof(kArtworkFunctions) / sizeof(kArtworkFunctions[0]); ++i) {
        const sol::object fn = spec.get<sol::object>(kArtworkFunctions[i]);
        if (fn.get_type() != sol::type::function) {
          return register_error(
              L, "能力 artwork_read 需要函数 " +
                     std::string(kArtworkFunctions[i]));
        }
        *refs[i] = sol::main_protected_function(fn);
      }
    }
    if (has_lyrics_read) {
      sol::main_protected_function *refs[] = {&callbacks->get_lyrics};
      for (std::size_t i = 0;
           i < sizeof(kLyricsFunctions) / sizeof(kLyricsFunctions[0]); ++i) {
        const sol::object fn = spec.get<sol::object>(kLyricsFunctions[i]);
        if (fn.get_type() != sol::type::function) {
          return register_error(
              L, "能力 lyrics_read 需要函数 " +
                     std::string(kLyricsFunctions[i]));
        }
        *refs[i] = sol::main_protected_function(fn);
      }
    }
    if (has_info_read) {
      sol::main_protected_function *refs[] = {&callbacks->get_album_info,
                                              &callbacks->get_artist_info};
      for (std::size_t i = 0;
           i < sizeof(kInfoFunctions) / sizeof(kInfoFunctions[0]); ++i) {
        const sol::object fn = spec.get<sol::object>(kInfoFunctions[i]);
        if (fn.get_type() != sol::type::function) {
          return register_error(
              L, "能力 info_read 需要函数 " +
                     std::string(kInfoFunctions[i]));
        }
        *refs[i] = sol::main_protected_function(fn);
      }
    }
    if (has_search) {
      sol::main_protected_function *refs[] = {&callbacks->search};
      for (std::size_t i = 0;
           i < sizeof(kSearchFunctions) / sizeof(kSearchFunctions[0]); ++i) {
        const sol::object fn = spec.get<sol::object>(kSearchFunctions[i]);
        if (fn.get_type() != sol::type::function) {
          return register_error(
              L, "能力 search 需要函数 " +
                     std::string(kSearchFunctions[i]));
        }
        *refs[i] = sol::main_protected_function(fn);
      }
    }
    if (!has_catalog_read && !has_playlist_read && !has_stream_resolve &&
        !has_artwork_read && !has_lyrics_read && !has_info_read &&
        !has_search) {
      std::cerr << "[plugin:" << raw->plugin_id << "] [warn] library '"
                << library_id << "' 没有声明任何能力\n";
    }

    media_library::CapabilitySet capabilities;
    if (has_catalog_read) {
      media_library::CapabilityState capability;
      capability.id = media_library::CapabilityId::CatalogRead;
      capability.supported = true;
      capability.available = true;
      capabilities.items.push_back(capability);
    }
    if (has_playlist_read) {
      media_library::CapabilityState capability;
      capability.id = media_library::CapabilityId::PlaylistRead;
      capability.supported = true;
      capability.available = true;
      capabilities.items.push_back(capability);
    }
    if (has_stream_resolve) {
      media_library::CapabilityState capability;
      capability.id = media_library::CapabilityId::StreamResolve;
      capability.supported = true;
      capability.available = true;
      capabilities.items.push_back(capability);
    }
    if (has_artwork_read) {
      media_library::CapabilityState capability;
      capability.id = media_library::CapabilityId::ArtworkRead;
      capability.supported = true;
      capability.available = true;
      capabilities.items.push_back(capability);
    }
    if (has_lyrics_read) {
      media_library::CapabilityState capability;
      capability.id = media_library::CapabilityId::LyricsRead;
      capability.supported = true;
      capability.available = true;
      capabilities.items.push_back(capability);
    }
    if (has_info_read) {
      media_library::CapabilityState capability;
      capability.id = media_library::CapabilityId::InfoRead;
      capability.supported = true;
      capability.available = true;
      capabilities.items.push_back(capability);
    }
    if (has_search) {
      media_library::CapabilityState capability;
      capability.id = media_library::CapabilityId::Search;
      capability.supported = true;
      capability.available = true;
      capabilities.items.push_back(capability);
    }

    auto instance = std::make_shared<LuaLibrary>(
        library_id, display_name, std::move(capabilities), raw->executor,
        std::move(callbacks));
    raw->pending.push_back(PendingLibrary{library_id, display_name, priority,
                                          std::move(instance)});
    sol::variadic_results out;
    out.push_back(sol::make_object(L, true));
    return out;
  };
  return Status::success();
}

Status MediaLibraryModule::commit(const PluginModuleContext &ctx) {
  PluginState *state = nullptr;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = states_.find(ctx.plugin_id);
    if (it == states_.end()) {
      return Status::failure(media_library::Error::make(
          media_library::ErrorCode::Internal,
          "missing plugin state: " + ctx.plugin_id));
    }
    state = it->second.get();
  }

  if (state->committed) {
    return Status::failure(media_library::Error::make(
        media_library::ErrorCode::Internal,
        "plugin already committed: " + ctx.plugin_id));
  }
  if (state->pending.empty()) {
    state->committed = true;
    return Status::success();
  }
  if (!registry_) {
    return Status::failure(media_library::Error::make(
        media_library::ErrorCode::ProviderUnavailable,
        "library registry is not configured"));
  }

  for (const auto &library : state->pending) {
    if (registry_->find(library.library_id).has_value()) {
      return Status::failure(media_library::Error::make(
          media_library::ErrorCode::Conflict,
          "库 id 已注册: " + library.library_id));
    }
  }

  std::vector<std::string> added;
  for (const auto &library : state->pending) {
    media_library::LibraryRegistration registration;
    registration.library_id = library.library_id;
    registration.display_name = library.display_name;
    registration.platform = media_library::PlatformKind::Lua;
    registration.priority = library.priority;
    registration.enabled = true;

    const Status status = registry_->add(library.instance, registration);
    if (!status.ok()) {
      for (auto it = added.rbegin(); it != added.rend(); ++it) {
        registry_->remove(*it);
      }
      return Status::failure(media_library::Error::make(
          status.error().code, "注册库 '" + library.library_id +
                                   "' 失败: " + status.error().message));
    }
    added.push_back(library.library_id);
  }
  state->committed = true;
  return Status::success();
}

void MediaLibraryModule::discard(const PluginModuleContext &ctx) noexcept {
  PluginState *state = nullptr;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = states_.find(ctx.plugin_id);
    if (it == states_.end()) {
      return;
    }
    state = it->second.get();
  }
  if (state->committed && registry_) {
    for (const auto &library : state->pending) {
      registry_->remove(library.library_id);
    }
  }
  for (auto &library : state->pending) {
    if (library.instance) {
      library.instance->release_callbacks();
    }
  }
  state->pending.clear();
  state->committed = false;
}

void MediaLibraryModule::close() noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  states_.clear();
  registry_.reset();
}

} // namespace musicd::plugin
