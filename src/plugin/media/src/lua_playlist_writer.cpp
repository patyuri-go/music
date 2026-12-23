#include "plugin/media/lua_playlist_writer.h"

#include "lua_domain_convert.h"

#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace musicd::plugin {

using namespace media_library;
using namespace lua_domain_convert;

namespace {

constexpr const char *kCapability = "playlist_write";

struct PlaylistWriteCallState {
  Playlist playlist;
  std::optional<Error> script_error;
};

bool valid_playlist_ref(const std::string &library_id,
                        const SourceRef &ref) {
  return ref.library_id == library_id &&
         ref.entity_type == EntityType::Playlist && !ref.entity_id.empty();
}

bool valid_track_ref(const std::string &library_id, const SourceRef &ref) {
  return ref.library_id == library_id &&
         ref.entity_type == EntityType::Track && !ref.entity_id.empty();
}

std::optional<Error> check_playlist_ref(const std::string &library_id,
                                        const PlaylistRef &ref,
                                        const char *method) {
  if (valid_playlist_ref(library_id, ref)) {
    return std::nullopt;
  }
  std::string invalid;
  invalid_ref(invalid, method);
  return Error::make(ErrorCode::InvalidRequest, invalid);
}

// C++ 侧 0-based 下标转 Lua 1-based；返回 false 表示溢出。
bool to_lua_index(std::size_t value, lua_Integer &out) {
  constexpr std::size_t kMax = static_cast<std::size_t>(
      std::numeric_limits<lua_Integer>::max());
  if (value >= kMax) {
    return false;
  }
  out = static_cast<lua_Integer>(value) + 1;
  return true;
}

bool to_lua_position(std::size_t value, lua_Integer &out) {
  constexpr std::size_t kMax = static_cast<std::size_t>(
      std::numeric_limits<lua_Integer>::max());
  if (value > kMax) {
    return false;
  }
  out = static_cast<lua_Integer>(value);
  return true;
}

sol::table make_ref_array_table(sol::state_view lua,
                                const std::vector<SourceRef> &refs) {
  sol::table array = lua.create_table(static_cast<int>(refs.size()), 0);
  for (std::size_t i = 0; i < refs.size(); ++i) {
    array[i + 1] = make_ref_table(lua, refs[i]);
  }
  return array;
}

sol::table make_index_array_table(sol::state_view lua,
                                  const std::vector<lua_Integer> &values) {
  sol::table array = lua.create_table(static_cast<int>(values.size()), 0);
  for (std::size_t i = 0; i < values.size(); ++i) {
    array[i + 1] = values[i];
  }
  return array;
}

} // namespace

LuaPlaylistWriter::LuaPlaylistWriter(std::string library_id,
                                     std::shared_ptr<PluginExecutor> executor,
                                     LuaLibrary::CallbacksPtr callbacks)
    : library_id_(std::move(library_id)), executor_(std::move(executor)),
      callbacks_(std::move(callbacks)) {}

Error LuaPlaylistWriter::annotate(Error error) const {
  error.library_id = library_id_;
  error.capability = kCapability;
  return error;
}

std::optional<Error>
LuaPlaylistWriter::invoke(CallbackMember callback, const char *method,
                          std::function<int(sol::state_view)> push_args,
                          std::optional<PlaylistRef> expected_ref,
                          bool expect_bool, const CallContext &ctx,
                          Playlist &playlist) {
  if (ctx.stopped()) {
    return annotate(ctx.stop_error());
  }

  auto call_state = std::make_shared<PlaylistWriteCallState>();
  std::string method_name(method);
  std::string error;
  const LuaCallStatus status = executor_->call_lua(
      [callbacks = callbacks_, callback, push_args = std::move(push_args),
       ctx](sol::state_view lua) -> int {
        if (!callbacks || !(callbacks.get()->*callback).valid()) {
          return -1;
        }
        sol::stack::push(lua, callbacks.get()->*callback);
        const int argc = push_args(lua);
        sol::stack::push(lua, make_ctx_table(lua, ctx));
        return argc + 1;
      },
      [call_state, method_name, library_id = library_id_, expected_ref,
       expect_bool](sol::state_view lua, int result_count,
                    std::string &read_error) {
        auto &script_error = call_state->script_error;
        auto &result_playlist = call_state->playlist;
        if (expect_bool) {
          if (result_count <= 0) {
            fail(read_error, method_name + " 没有返回值");
            return false;
          }
          const sol::object first = sol::stack::get<sol::object>(lua, 1);
          if (is_nil(first)) {
            std::optional<sol::object> value;
            return read_call_result(lua, result_count, method_name.c_str(),
                                    script_error, value, read_error);
          }
          if (first.get_type() == sol::type::boolean && first.as<bool>()) {
            return true;
          }
          script_error = Error::make(
              ErrorCode::InvalidRequest,
              method_name + " 必须返回 true 或 nil, err");
          return true;
        }
        std::optional<sol::object> value;
        if (!read_call_result(lua, result_count, method_name.c_str(),
                              script_error, value, read_error)) {
          return false;
        }
        if (script_error.has_value()) {
          return true;
        }
        if (!read_playlist(*value, library_id, result_playlist, read_error)) {
          return false;
        }
        if (expected_ref.has_value() &&
            !(result_playlist.ref == *expected_ref)) {
          script_error = Error::make(
              ErrorCode::InvalidRequest,
              method_name + " 返回的 ref 与请求不一致");
        }
        return true;
      },
      ctx.cancel, error);

  if (status == LuaCallStatus::Stopped) {
    return annotate(stopped_error(ctx));
  }
  if (status == LuaCallStatus::Error) {
    return annotate(Error::make(
        ErrorCode::Internal,
        error.empty() ? std::string("Lua ") + method + " 调用失败" : error));
  }
  if (call_state->script_error.has_value()) {
    return annotate(*call_state->script_error);
  }
  playlist = std::move(call_state->playlist);
  return std::nullopt;
}

Result<Playlist>
LuaPlaylistWriter::create_playlist(const std::string &name,
                                   const std::string &description,
                                   const CallContext &ctx) {
  if (ctx.stopped()) {
    return Result<Playlist>::failure(annotate(ctx.stop_error()));
  }
  Playlist playlist;
  auto error = invoke(
      &LuaLibrary::Callbacks::create_playlist, "create_playlist",
      [name, description](sol::state_view lua) -> int {
        sol::stack::push(lua, name);
        sol::stack::push(lua, description);
        return 2;
      },
      std::nullopt, false, ctx, playlist);
  if (error.has_value()) {
    return Result<Playlist>::failure(*error);
  }
  return Result<Playlist>::success(std::move(playlist));
}

Result<Playlist>
LuaPlaylistWriter::rename_playlist(const PlaylistRef &ref,
                                   const std::string &name,
                                   const CallContext &ctx) {
  if (ctx.stopped()) {
    return Result<Playlist>::failure(annotate(ctx.stop_error()));
  }
  if (auto invalid = check_playlist_ref(library_id_, ref, "rename_playlist")) {
    return Result<Playlist>::failure(annotate(*invalid));
  }
  Playlist playlist;
  auto error = invoke(
      &LuaLibrary::Callbacks::rename_playlist, "rename_playlist",
      [ref, name](sol::state_view lua) -> int {
        sol::stack::push(lua, make_ref_table(lua, ref));
        sol::stack::push(lua, name);
        return 2;
      },
      std::optional<PlaylistRef>(ref), false, ctx, playlist);
  if (error.has_value()) {
    return Result<Playlist>::failure(*error);
  }
  return Result<Playlist>::success(std::move(playlist));
}

Result<Playlist>
LuaPlaylistWriter::update_description(const PlaylistRef &ref,
                                      const std::string &description,
                                      const CallContext &ctx) {
  if (ctx.stopped()) {
    return Result<Playlist>::failure(annotate(ctx.stop_error()));
  }
  if (auto invalid =
          check_playlist_ref(library_id_, ref, "update_description")) {
    return Result<Playlist>::failure(annotate(*invalid));
  }
  Playlist playlist;
  auto error = invoke(
      &LuaLibrary::Callbacks::update_description, "update_description",
      [ref, description](sol::state_view lua) -> int {
        sol::stack::push(lua, make_ref_table(lua, ref));
        sol::stack::push(lua, description);
        return 2;
      },
      std::optional<PlaylistRef>(ref), false, ctx, playlist);
  if (error.has_value()) {
    return Result<Playlist>::failure(*error);
  }
  return Result<Playlist>::success(std::move(playlist));
}

Status LuaPlaylistWriter::delete_playlist(const PlaylistRef &ref,
                                          const CallContext &ctx) {
  if (ctx.stopped()) {
    return Status::failure(annotate(ctx.stop_error()));
  }
  if (auto invalid = check_playlist_ref(library_id_, ref, "delete_playlist")) {
    return Status::failure(annotate(*invalid));
  }
  Playlist unused;
  auto error = invoke(
      &LuaLibrary::Callbacks::delete_playlist, "delete_playlist",
      [ref](sol::state_view lua) -> int {
        sol::stack::push(lua, make_ref_table(lua, ref));
        return 1;
      },
      std::nullopt, true, ctx, unused);
  if (error.has_value()) {
    return Status::failure(*error);
  }
  return Status::success();
}

Result<Playlist>
LuaPlaylistWriter::add_tracks(const PlaylistRef &ref,
                              const std::vector<TrackRef> &tracks,
                              std::optional<std::size_t> position,
                              const CallContext &ctx) {
  if (ctx.stopped()) {
    return Result<Playlist>::failure(annotate(ctx.stop_error()));
  }
  if (auto invalid = check_playlist_ref(library_id_, ref, "add_tracks")) {
    return Result<Playlist>::failure(annotate(*invalid));
  }
  for (std::size_t i = 0; i < tracks.size(); ++i) {
    if (!valid_track_ref(library_id_, tracks[i])) {
      return Result<Playlist>::failure(annotate(Error::make(
          ErrorCode::InvalidRequest,
          std::string("add_tracks 的 tracks[") + std::to_string(i + 1) +
              "] 不属于本库或类型不匹配")));
    }
  }
  lua_Integer lua_position = 0;
  if (position.has_value() && !to_lua_position(*position, lua_position)) {
    return Result<Playlist>::failure(annotate(Error::make(
        ErrorCode::InvalidRequest, "add_tracks 的 position 超出范围")));
  }
  Playlist playlist;
  auto error = invoke(
      &LuaLibrary::Callbacks::add_tracks, "add_tracks",
      [ref, tracks, position, lua_position](sol::state_view lua) -> int {
        sol::stack::push(lua, make_ref_table(lua, ref));
        sol::stack::push(lua, make_ref_array_table(lua, tracks));
        if (position.has_value()) {
          sol::stack::push(lua, lua_position);
        } else {
          sol::stack::push(lua, sol::lua_nil);
        }
        return 3;
      },
      std::optional<PlaylistRef>(ref), false, ctx, playlist);
  if (error.has_value()) {
    return Result<Playlist>::failure(*error);
  }
  return Result<Playlist>::success(std::move(playlist));
}

Result<Playlist>
LuaPlaylistWriter::remove_tracks(const PlaylistRef &ref,
                                 const std::vector<std::size_t> &indices,
                                 const CallContext &ctx) {
  if (ctx.stopped()) {
    return Result<Playlist>::failure(annotate(ctx.stop_error()));
  }
  if (auto invalid = check_playlist_ref(library_id_, ref, "remove_tracks")) {
    return Result<Playlist>::failure(annotate(*invalid));
  }
  std::vector<lua_Integer> lua_indices;
  lua_indices.reserve(indices.size());
  for (std::size_t i = 0; i < indices.size(); ++i) {
    if (i > 0 && indices[i] <= indices[i - 1]) {
      return Result<Playlist>::failure(annotate(Error::make(
          ErrorCode::InvalidRequest,
          "remove_tracks 的 indices 必须严格升序且无重复")));
    }
    lua_Integer value = 0;
    if (!to_lua_index(indices[i], value)) {
      return Result<Playlist>::failure(annotate(Error::make(
          ErrorCode::InvalidRequest, "remove_tracks 的 indices 超出范围")));
    }
    lua_indices.push_back(value);
  }
  Playlist playlist;
  auto error = invoke(
      &LuaLibrary::Callbacks::remove_tracks, "remove_tracks",
      [ref, lua_indices](sol::state_view lua) -> int {
        sol::stack::push(lua, make_ref_table(lua, ref));
        sol::stack::push(lua, make_index_array_table(lua, lua_indices));
        return 2;
      },
      std::optional<PlaylistRef>(ref), false, ctx, playlist);
  if (error.has_value()) {
    return Result<Playlist>::failure(*error);
  }
  return Result<Playlist>::success(std::move(playlist));
}

Result<Playlist>
LuaPlaylistWriter::move_track(const PlaylistRef &ref, std::size_t from,
                              std::size_t to, const CallContext &ctx) {
  if (ctx.stopped()) {
    return Result<Playlist>::failure(annotate(ctx.stop_error()));
  }
  if (auto invalid = check_playlist_ref(library_id_, ref, "move_track")) {
    return Result<Playlist>::failure(annotate(*invalid));
  }
  lua_Integer lua_from = 0;
  lua_Integer lua_to = 0;
  if (!to_lua_index(from, lua_from) || !to_lua_index(to, lua_to)) {
    return Result<Playlist>::failure(annotate(Error::make(
        ErrorCode::InvalidRequest, "move_track 的 from/to 超出范围")));
  }
  Playlist playlist;
  auto error = invoke(
      &LuaLibrary::Callbacks::move_track, "move_track",
      [ref, lua_from, lua_to](sol::state_view lua) -> int {
        sol::stack::push(lua, make_ref_table(lua, ref));
        sol::stack::push(lua, lua_from);
        sol::stack::push(lua, lua_to);
        return 3;
      },
      std::optional<PlaylistRef>(ref), false, ctx, playlist);
  if (error.has_value()) {
    return Result<Playlist>::failure(*error);
  }
  return Result<Playlist>::success(std::move(playlist));
}

Result<Playlist>
LuaPlaylistWriter::clear_playlist(const PlaylistRef &ref,
                                  const CallContext &ctx) {
  if (ctx.stopped()) {
    return Result<Playlist>::failure(annotate(ctx.stop_error()));
  }
  if (auto invalid = check_playlist_ref(library_id_, ref, "clear_playlist")) {
    return Result<Playlist>::failure(annotate(*invalid));
  }
  Playlist playlist;
  auto error = invoke(
      &LuaLibrary::Callbacks::clear_playlist, "clear_playlist",
      [ref](sol::state_view lua) -> int {
        sol::stack::push(lua, make_ref_table(lua, ref));
        return 1;
      },
      std::optional<PlaylistRef>(ref), false, ctx, playlist);
  if (error.has_value()) {
    return Result<Playlist>::failure(*error);
  }
  return Result<Playlist>::success(std::move(playlist));
}

} // namespace musicd::plugin
