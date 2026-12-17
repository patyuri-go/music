#include "plugin/media/media_library_module.h"

#include "core/config.h"
#include "core/lua_enums.h"
#include "media/domain.h"
#include "media/library.h"
#include "media/source_ref.h"
#include "media/stream_resolve.h"

#include <sol/sol.hpp>
#include <sol/utility/is_integer.hpp>

#include <cstdint>
#include <iostream>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace musicd::plugin {
namespace {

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

#define MUSICD_LUA_ENUM_ITEM(name, wire) {wire, wire},
constexpr musicd::LuaEnumItem kEntityTypeItems[] = {
    MEDIA_LIBRARY_ENTITY_TYPE_TABLE(MUSICD_LUA_ENUM_ITEM)};
constexpr musicd::LuaEnumItem kLyricsModeItems[] = {
    MEDIA_LIBRARY_LYRICS_MODE_TABLE(MUSICD_LUA_ENUM_ITEM)};
constexpr musicd::LuaEnumItem kLyricItemKindItems[] = {
    MEDIA_LIBRARY_LYRIC_ITEM_KIND_TABLE(MUSICD_LUA_ENUM_ITEM)};
constexpr musicd::LuaEnumItem kStreamIntentItems[] = {
    MEDIA_LIBRARY_STREAM_INTENT_TABLE(MUSICD_LUA_ENUM_ITEM)};
constexpr musicd::LuaEnumItem kCapabilityIdItems[] = {
    MEDIA_LIBRARY_CAPABILITY_ID_TABLE(MUSICD_LUA_ENUM_ITEM)};
#undef MUSICD_LUA_ENUM_ITEM

constexpr musicd::LuaEnumTable kMediaEnums[] = {
    {"entity_type", kEntityTypeItems,
     sizeof(kEntityTypeItems) / sizeof(kEntityTypeItems[0])},
    {"lyrics_mode", kLyricsModeItems,
     sizeof(kLyricsModeItems) / sizeof(kLyricsModeItems[0])},
    {"lyric_item_kind", kLyricItemKindItems,
     sizeof(kLyricItemKindItems) / sizeof(kLyricItemKindItems[0])},
    {"stream_intent", kStreamIntentItems,
     sizeof(kStreamIntentItems) / sizeof(kStreamIntentItems[0])},
    {"capability_id", kCapabilityIdItems,
     sizeof(kCapabilityIdItems) / sizeof(kCapabilityIdItems[0])},
};

// host.register_library 的失败返回值：nil, message。
sol::variadic_results register_error(lua_State *L, const std::string &message) {
  sol::variadic_results out;
  out.push_back(sol::object(L, sol::lua_nil));
  out.push_back(sol::make_object(L, message));
  return out;
}

} // namespace

MediaLibraryModule::MediaLibraryModule(
    std::shared_ptr<media_library::LibraryRegistry> registry,
    std::shared_ptr<media_library::LibraryPriorityTable> priorities,
    std::vector<std::string> reserved_library_ids)
    : registry_(std::move(registry)), priorities_(std::move(priorities)) {
  reserved_library_ids_.reserve(reserved_library_ids.size());
  for (std::string &id : reserved_library_ids) {
    reserved_library_ids_.insert(std::move(id));
  }
}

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

  // media 的 5 个枚举表与 core 注入的 2 个表合并；host.enums 本身仍是
  // 只读代理，重复注入同名枚举时覆盖旧表。
  lua_State *L = ctx.lua.lua_state();
  sol::stack::push(L, host);
  musicd::inject_lua_enums(L, -1, kMediaEnums,
                           sizeof(kMediaEnums) / sizeof(kMediaEnums[0]));
  lua_pop(L, 1);

  // 按值捕获保留 ID 集合：Lua 回调的生命周期可能跨越模块成员变化。
  host["register_library"] =
      [raw, reserved = reserved_library_ids_](
          sol::this_state ts, sol::variadic_args args)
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
    if (reserved.count(library_id) != 0) {
      return register_error(L, "库 id 与配置库冲突: " + library_id);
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
        const std::optional<media_library::CapabilityId> parsed =
            media_library::parse_capability(capability);
        if (!parsed) {
          return register_error(L, "未知能力 '" + capability + "'");
        }
        switch (*parsed) {
        case media_library::CapabilityId::CatalogRead:
          has_catalog_read = true;
          break;
        case media_library::CapabilityId::PlaylistRead:
          has_playlist_read = true;
          break;
        case media_library::CapabilityId::StreamResolve:
          has_stream_resolve = true;
          break;
        case media_library::CapabilityId::ArtworkRead:
          has_artwork_read = true;
          break;
        case media_library::CapabilityId::LyricsRead:
          has_lyrics_read = true;
          break;
        case media_library::CapabilityId::InfoRead:
          has_info_read = true;
          break;
        case media_library::CapabilityId::Search:
          has_search = true;
          break;
        default:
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

    // 可选数字优先级：{ aspect = number }。校验失败直接拒绝注册，
    // 已暂存的回调由 callbacks 析构时释放。
    std::map<std::string, std::int32_t> priorities;
    const sol::object priorities_obj = spec.get<sol::object>("priorities");
    if (priorities_obj.get_type() == sol::type::lua_nil) {
      // 可省略。
    } else if (priorities_obj.get_type() != sol::type::table) {
      return register_error(L, "register_library.priorities 必须是表");
    } else {
      const sol::table entries = priorities_obj.as<sol::table>();
      for (const auto &entry : entries) {
        const sol::object key = entry.first;
        if (key.get_type() != sol::type::string) {
          return register_error(
              L, "register_library.priorities 的 key 必须是 aspect 字符串");
        }
        const std::string aspect = key.as<std::string>();
        if (!config::known_library_aspect(aspect)) {
          return register_error(L, "priorities 含未知 aspect: " + aspect);
        }
        bool supported = false;
        if (aspect == "metadata") {
          supported = has_catalog_read;
        } else if (aspect == "lyrics") {
          supported = has_lyrics_read;
        } else if (aspect == "stream") {
          supported = has_stream_resolve;
        } else if (aspect == "artwork") {
          supported = has_artwork_read;
        } else if (aspect == "search") {
          supported = has_search;
        }
        if (!supported) {
          return register_error(L, "priorities." + aspect +
                                         " 需要声明对应能力");
        }
        const sol::object value = entry.second;
        if (!sol::utility::is_integer(value)) {
          return register_error(
              L, "priorities." + aspect + " 必须是整数");
        }
        const lua_Integer number = value.as<lua_Integer>();
        if (number < 0 || number > config::kMaxLibraryPriority) {
          return register_error(
              L, "priorities." + aspect + " 超出范围 (0-" +
                     std::to_string(config::kMaxLibraryPriority) + ")");
        }
        priorities[aspect] = static_cast<std::int32_t>(number);
      }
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
    raw->pending.push_back(PendingLibrary{library_id, display_name,
                                          std::move(priorities),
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
    registration.enabled = true;

    const Status status = registry_->add(library.instance, registration);
    if (!status.ok()) {
      for (auto it = added.rbegin(); it != added.rend(); ++it) {
        registry_->remove(*it);
      }
      if (priorities_ != nullptr) {
        for (const std::string &library_id : added) {
          priorities_->remove_plugin(library_id);
        }
      }
      return Status::failure(media_library::Error::make(
          status.error().code, "注册库 '" + library.library_id +
                                   "' 失败: " + status.error().message));
    }
    added.push_back(library.library_id);
    // 注册成功后才写入运行期优先级表。
    if (priorities_ != nullptr) {
      for (const auto &priority : library.priorities) {
        priorities_->set_plugin(priority.first, library.library_id,
                                priority.second);
      }
    }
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
  if (state->committed) {
    for (const auto &library : state->pending) {
      forget_priorities(library);
    }
  }
  for (const auto &library : state->pending) {
    if (library.instance) {
      library.instance->release_callbacks();
    }
  }
  state->pending.clear();
  state->committed = false;
}

void MediaLibraryModule::close() noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  for (const auto &entry : states_) {
    if (!entry.second->committed) {
      continue;
    }
    for (const auto &library : entry.second->pending) {
      forget_priorities(library);
    }
  }
  states_.clear();
  registry_.reset();
}

void MediaLibraryModule::forget_priorities(
    const PendingLibrary &library) noexcept {
  if (priorities_ == nullptr) {
    return;
  }
  priorities_->remove_plugin(library.library_id);
}

} // namespace musicd::plugin
