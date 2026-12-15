#include "plugin/media/media_library_module.h"

#include <lua.hpp>

#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace musicd::plugin {
namespace {

constexpr const char *kCatalogRead = "catalog_read";

constexpr const char *kCatalogFunctions[] = {
    "get_tracks", "get_album", "get_artist", "list_album_tracks",
    "list_artist_albums"};

void release_callbacks(lua_State *L, LuaLibrary::Callbacks &callbacks) {
  if (L == nullptr) {
    return;
  }
  int *refs[] = {&callbacks.get_tracks, &callbacks.get_album,
                 &callbacks.get_artist, &callbacks.list_album_tracks,
                 &callbacks.list_artist_albums};
  for (int *ref : refs) {
    if (*ref >= 0) {
      luaL_unref(L, LUA_REGISTRYINDEX, *ref);
      *ref = -1;
    }
  }
}

int register_error(lua_State *L, const std::string &message) {
  lua_pushnil(L);
  lua_pushlstring(L, message.data(), message.size());
  return 2;
}

bool is_known_v1_capability(const std::string &name) {
  return name == "search" || name == "stream_resolve" ||
         name == "lyrics_read" || name == "artwork_read";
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
  state->lua = ctx.lua;
  state->executor = ctx.executor;
  PluginState *raw = state.get();
  states_.emplace(ctx.plugin_id, std::move(state));

  lua_rawgeti(ctx.lua, LUA_REGISTRYINDEX, ctx.host_table_ref);
  if (!lua_istable(ctx.lua, -1)) {
    lua_pop(ctx.lua, 1);
    states_.erase(ctx.plugin_id);
    return Status::failure(media_library::Error::make(
        media_library::ErrorCode::Internal, "host table is not a table"));
  }
  lua_pushlightuserdata(ctx.lua, raw);
  lua_pushcclosure(ctx.lua, &MediaLibraryModule::lua_register_library, 1);
  lua_setfield(ctx.lua, -2, "register_library");
  lua_pop(ctx.lua, 1);
  return Status::success();
}

int MediaLibraryModule::lua_register_library(lua_State *L) {
  auto *state = static_cast<PluginState *>(
      lua_touserdata(L, lua_upvalueindex(1)));
  if (state == nullptr) {
    return register_error(L, "internal error: missing plugin state");
  }
  if (!lua_istable(L, 1)) {
    return register_error(L, "register_library 需要一个表参数");
  }

  lua_getfield(L, 1, "id");
  if (lua_type(L, -1) != LUA_TSTRING) {
    lua_pop(L, 1);
    return register_error(L, "register_library.id 必须是字符串");
  }
  const std::string library_id = lua_tostring(L, -1);
  lua_pop(L, 1);
  if (library_id.empty()) {
    return register_error(L, "register_library.id 不能为空");
  }
  for (const auto &pending : state->pending) {
    if (pending.library_id == library_id) {
      return register_error(L, "重复的库 id: " + library_id);
    }
  }

  std::string display_name = library_id;
  lua_getfield(L, 1, "display_name");
  if (lua_type(L, -1) == LUA_TSTRING) {
    display_name = lua_tostring(L, -1);
  } else if (!lua_isnil(L, -1)) {
    lua_pop(L, 1);
    return register_error(L, "register_library.display_name 必须是字符串");
  }
  lua_pop(L, 1);

  int priority = 0;
  lua_getfield(L, 1, "priority");
  if (lua_isinteger(L, -1)) {
    priority = static_cast<int>(lua_tointeger(L, -1));
  } else if (!lua_isnil(L, -1)) {
    lua_pop(L, 1);
    return register_error(L, "register_library.priority 必须是整数");
  }
  lua_pop(L, 1);

  bool has_catalog_read = false;
  lua_getfield(L, 1, "capabilities");
  if (lua_isnil(L, -1)) {
    lua_pop(L, 1);
  } else if (!lua_istable(L, -1)) {
    lua_pop(L, 1);
    return register_error(L, "register_library.capabilities 必须是数组");
  } else {
    const int capabilities_index = lua_gettop(L);
    const lua_Integer count = luaL_len(L, capabilities_index);
    for (lua_Integer i = 1; i <= count; ++i) {
      lua_rawgeti(L, capabilities_index, i);
      if (lua_type(L, -1) != LUA_TSTRING) {
        lua_pop(L, 2);
        return register_error(L, "capabilities 的元素必须是字符串");
      }
      const std::string capability = lua_tostring(L, -1);
      lua_pop(L, 1);
      if (capability == kCatalogRead) {
        has_catalog_read = true;
      } else if (is_known_v1_capability(capability)) {
        lua_pop(L, 1);
        return register_error(L, "能力 '" + capability +
                                      "' 本阶段尚未支持");
      } else {
        lua_pop(L, 1);
        return register_error(L, "未知能力 '" + capability + "'");
      }
    }
    lua_pop(L, 1);
  }

  auto callbacks = std::make_shared<LuaLibrary::Callbacks>();
  if (has_catalog_read) {
    int *refs[] = {&callbacks->get_tracks, &callbacks->get_album,
                   &callbacks->get_artist, &callbacks->list_album_tracks,
                   &callbacks->list_artist_albums};
    for (std::size_t i = 0;
         i < sizeof(kCatalogFunctions) / sizeof(kCatalogFunctions[0]); ++i) {
      lua_getfield(L, 1, kCatalogFunctions[i]);
      if (!lua_isfunction(L, -1)) {
        lua_pop(L, 1);
        release_callbacks(L, *callbacks);
        return register_error(
            L, "能力 catalog_read 需要函数 " +
                   std::string(kCatalogFunctions[i]));
      }
      *refs[i] = luaL_ref(L, LUA_REGISTRYINDEX);
    }
  } else {
    std::cerr << "[plugin:" << state->plugin_id << "] [warn] library '"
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

  auto instance = std::make_shared<LuaLibrary>(
      library_id, display_name, std::move(capabilities), state->executor,
      std::move(callbacks));
  state->pending.push_back(
      PendingLibrary{library_id, display_name, priority, std::move(instance)});
  lua_pushboolean(L, 1);
  return 1;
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
      library.instance->release_callbacks(ctx.lua);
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
