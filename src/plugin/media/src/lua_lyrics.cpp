#include "plugin/media/lua_lyrics.h"

#include "lua_domain_convert.h"

#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace musicd::plugin {
namespace {

using namespace media_library;
using namespace lua_domain_convert;

constexpr const char *kCapability = "lyrics_read";

struct LyricsCallState {
  TrackRef ref;
  Lyrics lyrics;
  std::optional<Error> script_error;
  std::optional<Error> call_error;
};

} // namespace

LuaLyrics::LuaLyrics(std::string library_id,
                     std::shared_ptr<PluginExecutor> executor,
                     LuaLibrary::CallbacksPtr callbacks)
    : library_id_(std::move(library_id)), executor_(std::move(executor)),
      callbacks_(std::move(callbacks)) {}

Error LuaLyrics::annotate(Error error) const {
  error.library_id = library_id_;
  error.capability = kCapability;
  return error;
}

Result<Lyrics> LuaLyrics::get_lyrics(const TrackRef &ref,
                                     const CallContext &ctx) {
  if (ctx.stopped()) {
    return Result<Lyrics>::failure(annotate(ctx.stop_error()));
  }
  if (ref.library_id != library_id_ || ref.entity_type != EntityType::Track ||
      ref.entity_id.empty()) {
    std::string invalid;
    invalid_ref(invalid, "get_lyrics");
    return Result<Lyrics>::failure(
        annotate(Error::make(ErrorCode::InvalidRequest, invalid)));
  }

  auto call_state = std::make_shared<LyricsCallState>();
  call_state->ref = ref;
  std::string error;
  const LuaCallStatus status = executor_->call_lua(
      [callbacks = callbacks_, call_state,
       ctx](sol::state_view lua) -> int {
        if (!callbacks || !callbacks->get_lyrics.valid()) {
          return -1;
        }
        sol::stack::push(lua, callbacks->get_lyrics);
        sol::stack::push(lua, make_ref_table(lua, call_state->ref));
        sol::stack::push(lua, make_ctx_table(lua, ctx));
        return 2;
      },
      [call_state](sol::state_view lua, int result_count,
                   std::string &read_error) {
        std::optional<sol::object> value;
        if (!read_call_result(lua, result_count, "get_lyrics",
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
              ErrorCode::InvalidRequest, "get_lyrics 未返回结果表");
          return true;
        }
        if (!read_lyrics(*value, call_state->lyrics, read_error)) {
          call_state->call_error =
              Error::make(ErrorCode::InvalidRequest, read_error);
          return true;
        }
        call_state->lyrics.track = call_state->ref;
        return true;
      },
      ctx.cancel, error);

  if (status == LuaCallStatus::Stopped) {
    return Result<Lyrics>::failure(annotate(stopped_error(ctx)));
  }
  if (status == LuaCallStatus::Error) {
    return Result<Lyrics>::failure(annotate(Error::make(
        ErrorCode::Internal,
        error.empty() ? "Lua get_lyrics 调用失败" : error)));
  }
  if (call_state->script_error.has_value()) {
    return Result<Lyrics>::failure(annotate(*call_state->script_error));
  }
  if (call_state->call_error.has_value()) {
    return Result<Lyrics>::failure(annotate(*call_state->call_error));
  }
  return Result<Lyrics>::success(std::move(call_state->lyrics));
}

} // namespace musicd::plugin
