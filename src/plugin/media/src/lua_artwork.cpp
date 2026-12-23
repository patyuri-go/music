#include "plugin/media/lua_artwork.h"

#include "lua_domain_convert.h"
#include "plugin/byte_io.h"

#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace musicd::plugin {
namespace {

using namespace media_library;
using namespace lua_domain_convert;

constexpr const char *kCapability = "artwork_read";

struct GetArtworkCallState {
  ArtworkRef artwork;
  std::optional<Error> script_error;
  std::optional<Error> call_error;
};

struct ArtworkLocationCallState {
  std::mutex mutex;
  bool abort_requested = false;
  ResolvedStream resolved;
  std::optional<Error> script_error;
  std::optional<Error> call_error;

  void set_stream(std::unique_ptr<io::IByteReader> stream) {
    std::lock_guard<std::mutex> lock(mutex);
    resolved.stream = std::move(stream);
    if (abort_requested && resolved.stream) {
      resolved.stream->abort();
    }
  }

  io::IByteReader *stream_ptr() {
    std::lock_guard<std::mutex> lock(mutex);
    return resolved.stream.get();
  }

  void request_abort() {
    std::lock_guard<std::mutex> lock(mutex);
    abort_requested = true;
    if (resolved.stream) {
      resolved.stream->abort();
    }
  }

  ResolvedStream take_resolved() {
    std::lock_guard<std::mutex> lock(mutex);
    return std::move(resolved);
  }
};

bool valid_entity_type(EntityType type) {
  switch (type) {
  case EntityType::Track:
  case EntityType::Album:
  case EntityType::Artist:
  case EntityType::AlbumArtist:
  case EntityType::Playlist:
    return true;
  }
  return false;
}

StreamMetadata build_metadata(const StreamMetadataFields &fields,
                              const SourceRef &owner,
                              const io::StreamInfo *reader_info) {
  StreamMetadata metadata;
  metadata.owner = owner;
  metadata.mime_type =
      fields.mime_type.value_or(reader_info ? reader_info->mime_type
                                            : std::string("image/jpeg"));
  if (metadata.mime_type.empty()) {
    metadata.mime_type = "image/jpeg";
  }
  const std::int64_t raw_size =
      fields.size_bytes.value_or(reader_info ? reader_info->size_bytes : -1);
  metadata.size_bytes = raw_size < -1 ? -1 : raw_size;
  metadata.seekable =
      fields.seekable.value_or(reader_info ? reader_info->seekable : false);
  if (fields.etag.has_value()) {
    metadata.etag = *fields.etag;
  } else if (reader_info != nullptr) {
    metadata.etag = reader_info->etag;
  }
  return metadata;
}

} // namespace

LuaArtwork::LuaArtwork(std::string library_id,
                       std::shared_ptr<PluginExecutor> executor,
                       LuaLibrary::CallbacksPtr callbacks)
    : library_id_(std::move(library_id)), executor_(std::move(executor)),
      callbacks_(std::move(callbacks)) {}

Error LuaArtwork::annotate(Error error) const {
  error.library_id = library_id_;
  error.capability = kCapability;
  return error;
}

Result<ArtworkRef> LuaArtwork::get_artwork(const SourceRef &owner,
                                           const CallContext &ctx) {
  if (ctx.stopped()) {
    return Result<ArtworkRef>::failure(annotate(ctx.stop_error()));
  }
  std::string invalid;
  if (owner.library_id != library_id_ || owner.entity_id.empty() ||
      !valid_entity_type(owner.entity_type)) {
    invalid_ref(invalid, "get_artwork");
    return Result<ArtworkRef>::failure(
        annotate(Error::make(ErrorCode::InvalidRequest, invalid)));
  }

  auto call_state = std::make_shared<GetArtworkCallState>();
  std::string error;
  const LuaCallStatus status = executor_->call_lua(
      [callbacks = callbacks_, owner, ctx](sol::state_view lua) -> int {
        if (!callbacks || !callbacks->get_artwork.valid()) {
          return -1;
        }
        sol::stack::push(lua, callbacks->get_artwork);
        sol::stack::push(lua, make_ref_table(lua, owner));
        sol::stack::push(lua, make_ctx_table(lua, ctx));
        return 2;
      },
      [call_state,
       library_id = library_id_](sol::state_view lua, int result_count,
                                 std::string &read_error) {
        std::optional<sol::object> value;
        if (!read_call_result(lua, result_count, "get_artwork",
                              call_state->script_error, value, read_error)) {
          call_state->call_error =
              Error::make(ErrorCode::InvalidRequest, read_error);
          return true;
        }
        if (call_state->script_error.has_value()) {
          return true;
        }
        std::optional<ArtworkRef> parsed;
        if (!read_artwork(*value, library_id, parsed, read_error)) {
          call_state->call_error =
              Error::make(ErrorCode::InvalidRequest, read_error);
          return true;
        }
        if (!parsed.has_value()) {
          call_state->call_error = Error::make(
              ErrorCode::InvalidRequest, "get_artwork 未返回封面表");
          return true;
        }
        call_state->artwork = std::move(*parsed);
        return true;
      },
      ctx.cancel, error);

  if (status == LuaCallStatus::Stopped) {
    return Result<ArtworkRef>::failure(annotate(stopped_error(ctx)));
  }
  if (status == LuaCallStatus::Error) {
    return Result<ArtworkRef>::failure(annotate(Error::make(
        ErrorCode::Internal,
        error.empty() ? "Lua get_artwork 调用失败" : error)));
  }
  if (call_state->script_error.has_value()) {
    return Result<ArtworkRef>::failure(annotate(*call_state->script_error));
  }
  if (call_state->call_error.has_value()) {
    return Result<ArtworkRef>::failure(annotate(*call_state->call_error));
  }
  return Result<ArtworkRef>::success(std::move(call_state->artwork));
}

Result<ResolvedStream>
LuaArtwork::artwork_location(const ArtworkRef &ref, StreamIntent intent,
                             const CallContext &ctx) {
  if (ctx.stopped()) {
    return Result<ResolvedStream>::failure(annotate(ctx.stop_error()));
  }
  std::string invalid;
  if (ref.owner.library_id != library_id_ || ref.owner.entity_id.empty() ||
      !valid_entity_type(ref.owner.entity_type)) {
    invalid_ref(invalid, "artwork_location");
    return Result<ResolvedStream>::failure(
        annotate(Error::make(ErrorCode::InvalidRequest, invalid)));
  }

  auto call_state = std::make_shared<ArtworkLocationCallState>();
  std::string error;
  const LuaCallStatus status = executor_->call_lua(
      [callbacks = callbacks_, ref, intent, ctx](sol::state_view lua) -> int {
        if (!callbacks || !callbacks->artwork_location.valid()) {
          return -1;
        }
        sol::stack::push(lua, callbacks->artwork_location);
        sol::stack::push(lua, make_artwork_table(lua, ref));
        sol::stack::push(lua, std::string(stream_intent_name(intent)));
        sol::stack::push(lua, make_ctx_table(lua, ctx));
        return 3;
      },
      [call_state, ref, intent](sol::state_view lua, int result_count,
                                std::string &read_error) {
        std::optional<sol::object> value;
        if (!read_call_result(lua, result_count, "artwork_location",
                              call_state->script_error, value, read_error)) {
          call_state->call_error =
              Error::make(ErrorCode::InvalidRequest, read_error);
          return true;
        }
        if (call_state->script_error.has_value()) {
          return true;
        }
        const sol::table result = value->as<sol::table>();

        StreamMetadataFields fields;
        if (!read_stream_metadata_fields(
                result.get<sol::object>("metadata"), fields, read_error)) {
          call_state->call_error =
              Error::make(ErrorCode::InvalidRequest, read_error);
          return true;
        }
        const sol::object reader_object =
            result.get<sol::object>("reader");

        if (intent == StreamIntent::MetadataOnly) {
          if (!is_nil(reader_object)) {
            call_state->call_error = Error::make(
                ErrorCode::InvalidRequest,
                "metadata_only 不能返回 reader");
            return true;
          }
          call_state->resolved.metadata =
              build_metadata(fields, ref.owner, nullptr);
          return true;
        }

        auto taken = take_byte_reader(reader_object);
        if (!taken.ok()) {
          call_state->call_error = taken.error();
          return true;
        }
        // 先交给 call_state，后续任何校验失败都由调用方 request_abort()
        // 统一 abort，也允许取消方在转换进行中安全触发 abort。
        call_state->set_stream(std::move(taken).value());
        io::IByteReader *stream = call_state->stream_ptr();
        if (stream == nullptr) {
          call_state->call_error =
              Error::make(ErrorCode::Internal, "图片 reader 已失效");
          return true;
        }
        io::IStreamMetadata *metadata = io::as_stream_metadata(stream);
        if (metadata == nullptr) {
          call_state->call_error = Error::make(
              ErrorCode::Internal,
              "open_stream 的 reader 必须实现流元数据能力");
          return true;
        }
        Status prepared = Status::success();
        try {
          prepared = metadata->prepare();
        } catch (const std::exception &exception) {
          call_state->call_error =
              Error::make(ErrorCode::Internal, exception.what());
          return true;
        } catch (...) {
          call_state->call_error =
              Error::make(ErrorCode::Internal, "准备流元数据异常");
          return true;
        }
        if (!prepared.ok()) {
          call_state->call_error = prepared.error();
          return true;
        }
        io::StreamInfo info;
        try {
          info = metadata->info();
        } catch (const std::exception &exception) {
          call_state->call_error =
              Error::make(ErrorCode::Internal, exception.what());
          return true;
        } catch (...) {
          call_state->call_error = Error::make(
              ErrorCode::Internal, "读取 reader 元数据异常");
          return true;
        }
        StreamMetadata stream_metadata =
            build_metadata(fields, ref.owner, &info);
        if (stream_metadata.seekable &&
            io::as_seekable(stream) == nullptr) {
          call_state->call_error = Error::make(
              ErrorCode::Internal,
              "metadata.seekable 为 true，但 reader 不支持 seek");
          return true;
        }
        call_state->resolved.metadata = std::move(stream_metadata);
        return true;
      },
      ctx.cancel, error);

  if (status == LuaCallStatus::Stopped) {
    call_state->request_abort();
    return Result<ResolvedStream>::failure(
        annotate(stopped_error(ctx)));
  }
  if (status == LuaCallStatus::Error) {
    call_state->request_abort();
    return Result<ResolvedStream>::failure(annotate(Error::make(
        ErrorCode::Internal,
        error.empty() ? "Lua artwork_location 调用失败" : error)));
  }
  if (call_state->script_error.has_value()) {
    call_state->request_abort();
    return Result<ResolvedStream>::failure(
        annotate(*call_state->script_error));
  }
  if (call_state->call_error.has_value()) {
    call_state->request_abort();
    return Result<ResolvedStream>::failure(
        annotate(*call_state->call_error));
  }
  return Result<ResolvedStream>::success(call_state->take_resolved());
}

} // namespace musicd::plugin
