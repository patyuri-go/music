#include "plugin/media/lua_playlist_reader.h"

#include "lua_domain_convert.h"

#include <optional>
#include <string>
#include <utility>

namespace musicd::plugin {

using namespace media_library;
using namespace lua_domain_convert;

namespace {

constexpr const char *kCapability = "playlist_read";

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

  Page<Playlist> playlists;
  std::optional<Error> script_error;
  std::string error;
  const LuaCallStatus status = executor_->call_lua(
      [this, &page, &ctx](sol::state_view lua) -> int {
        if (!callbacks_ || !callbacks_->list_playlists.valid()) {
          return -1;
        }
        sol::stack::push(lua, callbacks_->list_playlists);
        sol::stack::push(lua, make_page_table(lua, page));
        sol::stack::push(lua, make_ctx_table(lua, ctx));
        return 2;
      },
      [this, &playlists, &script_error](sol::state_view lua,
                                        int result_count,
                                        std::string &read_error) {
        std::optional<sol::object> value;
        if (!read_call_result(lua, result_count, "list_playlists",
                              script_error, value, read_error)) {
          return false;
        }
        if (script_error.has_value()) {
          return true;
        }
        return read_page<Playlist>(
            *value, "list_playlists",
            [this](const sol::object &item, Playlist &out,
                   std::string &item_error) {
              return read_playlist(item, library_id_, out, item_error);
            },
            playlists, read_error);
      },
      [&ctx]() { return ctx.stopped(); }, error);

  if (status == LuaCallStatus::Stopped) {
    return Result<Page<Playlist>>::failure(annotate(stopped_error(ctx)));
  }
  if (status == LuaCallStatus::Error) {
    return Result<Page<Playlist>>::failure(annotate(
        Error::make(ErrorCode::Internal,
                    error.empty() ? "Lua list_playlists 调用失败" : error)));
  }
  if (script_error.has_value()) {
    return Result<Page<Playlist>>::failure(annotate(*script_error));
  }
  return Result<Page<Playlist>>::success(std::move(playlists));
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

  Playlist playlist;
  std::optional<Error> script_error;
  std::string error;
  const LuaCallStatus status = executor_->call_lua(
      [this, &ref, &ctx](sol::state_view lua) -> int {
        if (!callbacks_ || !callbacks_->get_playlist.valid()) {
          return -1;
        }
        sol::stack::push(lua, callbacks_->get_playlist);
        sol::stack::push(lua, make_ref_table(lua, ref));
        sol::stack::push(lua, make_ctx_table(lua, ctx));
        return 2;
      },
      [this, &ref, &playlist, &script_error](sol::state_view lua,
                                             int result_count,
                                             std::string &read_error) {
        std::optional<sol::object> value;
        if (!read_call_result(lua, result_count, "get_playlist", script_error,
                              value, read_error)) {
          return false;
        }
        if (script_error.has_value()) {
          return true;
        }
        if (!read_playlist(*value, library_id_, playlist, read_error)) {
          return false;
        }
        if (!(playlist.ref == ref)) {
          return fail(read_error, "get_playlist 返回的 ref 与请求不一致");
        }
        return true;
      },
      [&ctx]() { return ctx.stopped(); }, error);

  if (status == LuaCallStatus::Stopped) {
    return Result<Playlist>::failure(annotate(stopped_error(ctx)));
  }
  if (status == LuaCallStatus::Error) {
    return Result<Playlist>::failure(annotate(Error::make(
        ErrorCode::Internal,
        error.empty() ? "Lua get_playlist 调用失败" : error)));
  }
  if (script_error.has_value()) {
    return Result<Playlist>::failure(annotate(*script_error));
  }
  return Result<Playlist>::success(std::move(playlist));
}

} // namespace musicd::plugin
