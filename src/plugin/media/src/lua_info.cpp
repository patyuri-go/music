#include "plugin/media/lua_info.h"

#include "lua_domain_convert.h"

#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace musicd::plugin {
namespace {

using namespace media_library;
using namespace lua_domain_convert;

constexpr const char *kCapability = "info_read";

struct AlbumInfoCallState {
  AlbumRef ref;
  AlbumInfo info;
  std::optional<Error> script_error;
  std::optional<Error> call_error;
};

struct ArtistInfoCallState {
  SourceRef ref;
  ArtistInfo info;
  std::optional<Error> script_error;
  std::optional<Error> call_error;
};

} // namespace

LuaInfo::LuaInfo(std::string library_id,
                 std::shared_ptr<PluginExecutor> executor,
                 LuaLibrary::CallbacksPtr callbacks)
    : library_id_(std::move(library_id)), executor_(std::move(executor)),
      callbacks_(std::move(callbacks)) {}

Error LuaInfo::annotate(Error error) const {
  error.library_id = library_id_;
  error.capability = kCapability;
  return error;
}

Result<AlbumInfo> LuaInfo::get_album_info(const AlbumRef &ref,
                                          const CallContext &ctx) {
  if (ctx.stopped()) {
    return Result<AlbumInfo>::failure(annotate(ctx.stop_error()));
  }
  if (ref.library_id != library_id_ || ref.entity_type != EntityType::Album ||
      ref.entity_id.empty()) {
    std::string invalid;
    invalid_ref(invalid, "get_album_info");
    return Result<AlbumInfo>::failure(
        annotate(Error::make(ErrorCode::InvalidRequest, invalid)));
  }

  auto call_state = std::make_shared<AlbumInfoCallState>();
  call_state->ref = ref;
  std::string error;
  const LuaCallStatus status = executor_->call_lua(
      [callbacks = callbacks_, call_state,
       ctx](sol::state_view lua) -> int {
        if (!callbacks || !callbacks->get_album_info.valid()) {
          return -1;
        }
        sol::stack::push(lua, callbacks->get_album_info);
        sol::stack::push(lua, make_ref_table(lua, call_state->ref));
        sol::stack::push(lua, make_ctx_table(lua, ctx));
        return 2;
      },
      [call_state](sol::state_view lua, int result_count,
                   std::string &read_error) {
        std::optional<sol::object> value;
        if (!read_call_result(lua, result_count, "get_album_info",
                              call_state->script_error, value, read_error)) {
          call_state->call_error =
              Error::make(ErrorCode::InvalidRequest, read_error);
          return true;
        }
        if (call_state->script_error.has_value()) {
          return true;
        }
        if (!value.has_value() || value->get_type() != sol::type::table) {
          call_state->call_error = Error::make(
              ErrorCode::InvalidRequest, "get_album_info 未返回结果表");
          return true;
        }
        if (!read_info_description(*value, call_state->info.description,
                                   read_error)) {
          call_state->call_error =
              Error::make(ErrorCode::InvalidRequest, read_error);
          return true;
        }
        call_state->info.ref = call_state->ref;
        return true;
      },
      ctx.cancel, error);

  if (status == LuaCallStatus::Stopped) {
    return Result<AlbumInfo>::failure(annotate(stopped_error(ctx)));
  }
  if (status == LuaCallStatus::Error) {
    return Result<AlbumInfo>::failure(annotate(Error::make(
        ErrorCode::Internal,
        error.empty() ? "Lua get_album_info 调用失败" : error)));
  }
  if (call_state->script_error.has_value()) {
    return Result<AlbumInfo>::failure(annotate(*call_state->script_error));
  }
  if (call_state->call_error.has_value()) {
    return Result<AlbumInfo>::failure(annotate(*call_state->call_error));
  }
  return Result<AlbumInfo>::success(std::move(call_state->info));
}

Result<ArtistInfo> LuaInfo::get_artist_info(const SourceRef &ref,
                                            const CallContext &ctx) {
  if (ctx.stopped()) {
    return Result<ArtistInfo>::failure(annotate(ctx.stop_error()));
  }
  if (ref.library_id != library_id_ ||
      (ref.entity_type != EntityType::Artist &&
       ref.entity_type != EntityType::AlbumArtist) ||
      ref.entity_id.empty()) {
    std::string invalid;
    invalid_ref(invalid, "get_artist_info");
    return Result<ArtistInfo>::failure(
        annotate(Error::make(ErrorCode::InvalidRequest, invalid)));
  }

  auto call_state = std::make_shared<ArtistInfoCallState>();
  call_state->ref = ref;
  std::string error;
  const LuaCallStatus status = executor_->call_lua(
      [callbacks = callbacks_, call_state,
       ctx](sol::state_view lua) -> int {
        if (!callbacks || !callbacks->get_artist_info.valid()) {
          return -1;
        }
        sol::stack::push(lua, callbacks->get_artist_info);
        sol::stack::push(lua, make_ref_table(lua, call_state->ref));
        sol::stack::push(lua, make_ctx_table(lua, ctx));
        return 2;
      },
      [call_state](sol::state_view lua, int result_count,
                   std::string &read_error) {
        std::optional<sol::object> value;
        if (!read_call_result(lua, result_count, "get_artist_info",
                              call_state->script_error, value, read_error)) {
          call_state->call_error =
              Error::make(ErrorCode::InvalidRequest, read_error);
          return true;
        }
        if (call_state->script_error.has_value()) {
          return true;
        }
        if (!value.has_value() || value->get_type() != sol::type::table) {
          call_state->call_error = Error::make(
              ErrorCode::InvalidRequest, "get_artist_info 未返回结果表");
          return true;
        }
        if (!read_info_description(*value, call_state->info.description,
                                   read_error)) {
          call_state->call_error =
              Error::make(ErrorCode::InvalidRequest, read_error);
          return true;
        }
        call_state->info.ref = call_state->ref;
        return true;
      },
      ctx.cancel, error);

  if (status == LuaCallStatus::Stopped) {
    return Result<ArtistInfo>::failure(annotate(stopped_error(ctx)));
  }
  if (status == LuaCallStatus::Error) {
    return Result<ArtistInfo>::failure(annotate(Error::make(
        ErrorCode::Internal,
        error.empty() ? "Lua get_artist_info 调用失败" : error)));
  }
  if (call_state->script_error.has_value()) {
    return Result<ArtistInfo>::failure(annotate(*call_state->script_error));
  }
  if (call_state->call_error.has_value()) {
    return Result<ArtistInfo>::failure(annotate(*call_state->call_error));
  }
  return Result<ArtistInfo>::success(std::move(call_state->info));
}

} // namespace musicd::plugin
