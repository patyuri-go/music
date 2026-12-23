#include "plugin/media/lua_playlist_reader.h"

#include "lua_domain_convert.h"

#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace musicd::plugin {

using namespace media_library;
using namespace lua_domain_convert;

namespace {

constexpr const char *kCapability = "playlist_read";

struct PlaylistsCallState {
  PageRequest page;
  Page<Playlist> playlists;
  std::optional<Error> script_error;
};

struct PlaylistCallState {
  PlaylistRef ref;
  Playlist playlist;
  std::optional<Error> script_error;
};

} // namespace

LuaPlaylistReader::LuaPlaylistReader(std::string library_id,
                                     std::shared_ptr<PluginExecutor> executor,
                                     LuaLibrary::CallbacksPtr callbacks)
    : library_id_(std::move(library_id)), executor_(std::move(executor)),
      callbacks_(std::move(callbacks)) {}

Error LuaPlaylistReader::annotate(Error error) const {
  error.library_id = library_id_;
  error.capability = kCapability;
  return error;
}

Result<Page<Playlist>>
LuaPlaylistReader::list_playlists(const PageRequest &page,
                                  const CallContext &ctx) {
  if (ctx.stopped()) {
    return Result<Page<Playlist>>::failure(annotate(ctx.stop_error()));
  }

  auto call_state = std::make_shared<PlaylistsCallState>();
  call_state->page = page;
  std::string error;
  const LuaCallStatus status = executor_->call_lua(
      [callbacks = callbacks_, call_state,
       ctx](sol::state_view lua) -> int {
        if (!callbacks || !callbacks->list_playlists.valid()) {
          return -1;
        }
        sol::stack::push(lua, callbacks->list_playlists);
        sol::stack::push(lua, make_page_table(lua, call_state->page));
        sol::stack::push(lua, make_ctx_table(lua, ctx));
        return 2;
      },
      [call_state, library_id = library_id_](sol::state_view lua,
                                             int result_count,
                                             std::string &read_error) {
        std::optional<sol::object> value;
        if (!read_call_result(lua, result_count, "list_playlists",
                              call_state->script_error, value, read_error)) {
          return false;
        }
        if (call_state->script_error.has_value()) {
          return true;
        }
        return read_page<Playlist>(
            *value, "list_playlists",
            [library_id](const sol::object &item, Playlist &out,
                         std::string &item_error) {
              return read_playlist(item, library_id, out, item_error);
            },
            call_state->playlists, read_error);
      },
      ctx.cancel, error);

  if (status == LuaCallStatus::Stopped) {
    return Result<Page<Playlist>>::failure(annotate(stopped_error(ctx)));
  }
  if (status == LuaCallStatus::Error) {
    return Result<Page<Playlist>>::failure(annotate(
        Error::make(ErrorCode::Internal,
                    error.empty() ? "Lua list_playlists 调用失败" : error)));
  }
  if (call_state->script_error.has_value()) {
    return Result<Page<Playlist>>::failure(
        annotate(*call_state->script_error));
  }
  return Result<Page<Playlist>>::success(std::move(call_state->playlists));
}

Result<Playlist> LuaPlaylistReader::get_playlist(const PlaylistRef &ref,
                                                 const CallContext &ctx) {
  if (ctx.stopped()) {
    return Result<Playlist>::failure(annotate(ctx.stop_error()));
  }
  std::string invalid;
  if (ref.library_id != library_id_ ||
      ref.entity_type != EntityType::Playlist || ref.entity_id.empty()) {
    invalid_ref(invalid, "get_playlist");
    return Result<Playlist>::failure(
        annotate(Error::make(ErrorCode::InvalidRequest, invalid)));
  }

  auto call_state = std::make_shared<PlaylistCallState>();
  call_state->ref = ref;
  std::string error;
  const LuaCallStatus status = executor_->call_lua(
      [callbacks = callbacks_, call_state,
       ctx](sol::state_view lua) -> int {
        if (!callbacks || !callbacks->get_playlist.valid()) {
          return -1;
        }
        sol::stack::push(lua, callbacks->get_playlist);
        sol::stack::push(lua, make_ref_table(lua, call_state->ref));
        sol::stack::push(lua, make_ctx_table(lua, ctx));
        return 2;
      },
      [call_state, library_id = library_id_](sol::state_view lua,
                                             int result_count,
                                             std::string &read_error) {
        std::optional<sol::object> value;
        if (!read_call_result(lua, result_count, "get_playlist",
                              call_state->script_error, value, read_error)) {
          return false;
        }
        if (call_state->script_error.has_value()) {
          return true;
        }
        if (!read_playlist(*value, library_id, call_state->playlist,
                           read_error)) {
          return false;
        }
        if (!(call_state->playlist.ref == call_state->ref)) {
          return fail(read_error, "get_playlist 返回的 ref 与请求不一致");
        }
        return true;
      },
      ctx.cancel, error);

  if (status == LuaCallStatus::Stopped) {
    return Result<Playlist>::failure(annotate(stopped_error(ctx)));
  }
  if (status == LuaCallStatus::Error) {
    return Result<Playlist>::failure(annotate(Error::make(
        ErrorCode::Internal,
        error.empty() ? "Lua get_playlist 调用失败" : error)));
  }
  if (call_state->script_error.has_value()) {
    return Result<Playlist>::failure(annotate(*call_state->script_error));
  }
  return Result<Playlist>::success(std::move(call_state->playlist));
}

} // namespace musicd::plugin
