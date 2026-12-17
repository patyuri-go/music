#include "plugin/media/lua_stream_resolver.h"

#include "lua_domain_convert.h"
#include "plugin/byte_io.h"

#include <exception>
#include <optional>
#include <string>
#include <utility>

namespace musicd::plugin {
namespace {

using namespace media_library;
using namespace lua_domain_convert;

constexpr const char *kCapability = "stream_resolve";

const char *intent_name(StreamIntent intent) {
  switch (intent) {
  case StreamIntent::MetadataOnly:
    return "metadata_only";
  case StreamIntent::OpenStream:
    return "open_stream";
  }
  return "metadata_only";
}

StreamMetadata build_metadata(const StreamMetadataFields &fields,
                              const TrackRef &ref,
                              const io::StreamInfo *reader_info) {
  StreamMetadata metadata;
  metadata.owner = ref;
  metadata.mime_type =
      fields.mime_type.value_or(reader_info ? reader_info->mime_type
                                            : std::string());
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
  metadata.bitrate_kbps = fields.bitrate_kbps;
  metadata.quality = fields.quality;
  metadata.restrictions = fields.restrictions;
  return metadata;
}

} // namespace

LuaStreamResolver::LuaStreamResolver(std::string library_id,
                                     std::shared_ptr<PluginExecutor> executor,
                                     LuaLibrary::CallbacksPtr callbacks)
    : library_id_(std::move(library_id)), executor_(std::move(executor)),
      callbacks_(std::move(callbacks)) {}

Error LuaStreamResolver::annotate(Error error) const {
  error.library_id = library_id_;
  error.capability = kCapability;
  return error;
}

Result<ResolvedStream>
LuaStreamResolver::resolve_playback(const TrackRef &ref, StreamIntent intent,
                                    const CallContext &ctx) {
  if (ctx.stopped()) {
    return Result<ResolvedStream>::failure(annotate(ctx.stop_error()));
  }
  std::string invalid;
  if (ref.library_id != library_id_ || ref.entity_type != EntityType::Track ||
      ref.entity_id.empty()) {
    invalid_ref(invalid, "resolve_playback");
    return Result<ResolvedStream>::failure(
        annotate(Error::make(ErrorCode::InvalidRequest, invalid)));
  }

  ResolvedStream resolved;
  std::optional<Error> script_error;
  std::optional<Error> call_error;
  std::string error;
  const LuaCallStatus status = executor_->call_lua(
      [this, &ref, intent, &ctx](sol::state_view lua) -> int {
        if (!callbacks_ || !callbacks_->resolve_playback.valid()) {
          return -1;
        }
        sol::stack::push(lua, callbacks_->resolve_playback);
        sol::stack::push(lua, make_ref_table(lua, ref));
        sol::stack::push(lua, std::string(intent_name(intent)));
        sol::stack::push(lua, make_ctx_table(lua, ctx));
        return 3;
      },
      [&ref, intent, &resolved, &script_error,
       &call_error](sol::state_view lua, int result_count,
                    std::string &read_error) {
        std::optional<sol::object> value;
        if (!read_call_result(lua, result_count, "resolve_playback",
                              script_error, value, read_error)) {
          return false;
        }
        if (script_error.has_value()) {
          return true;
        }
        if (!value.has_value() ||
            value->get_type() != sol::type::table) {
          return fail(read_error, "resolve_playback 未返回结果表");
        }
        const sol::table result = value->as<sol::table>();

        StreamMetadataFields fields;
        if (!read_stream_metadata_fields(
                result.get<sol::object>("metadata"), fields, read_error)) {
          return false;
        }
        const sol::object reader_object =
            result.get<sol::object>("reader");

        if (intent == StreamIntent::MetadataOnly) {
          if (!is_nil(reader_object)) {
            call_error = Error::make(
                ErrorCode::InvalidRequest,
                "metadata_only 不能返回 reader");
            return true;
          }
          resolved.metadata = build_metadata(fields, ref, nullptr);
          return true;
        }

        auto taken = take_byte_reader(reader_object);
        if (!taken.ok()) {
          call_error = taken.error();
          return true;
        }
        std::unique_ptr<io::IByteReader> reader =
            std::move(taken).value();
        io::IStreamMetadata *metadata = io::as_stream_metadata(reader.get());
        if (metadata == nullptr) {
          call_error = Error::make(
              ErrorCode::Internal,
              "open_stream 的 reader 必须实现流元数据能力");
          return true;
        }
        Status prepared = Status::success();
        try {
          prepared = metadata->prepare();
        } catch (const std::exception &exception) {
          call_error = Error::make(ErrorCode::Internal, exception.what());
          return true;
        } catch (...) {
          call_error = Error::make(ErrorCode::Internal,
                                   "准备流元数据异常");
          return true;
        }
        if (!prepared.ok()) {
          call_error = prepared.error();
          return true;
        }
        io::StreamInfo info;
        try {
          info = metadata->info();
        } catch (const std::exception &exception) {
          call_error =
              Error::make(ErrorCode::Internal, exception.what());
          return true;
        } catch (...) {
          call_error = Error::make(ErrorCode::Internal,
                                   "读取 reader 元数据异常");
          return true;
        }
        StreamMetadata stream_metadata =
            build_metadata(fields, ref, &info);
        if (stream_metadata.seekable &&
            io::as_seekable(reader.get()) == nullptr) {
          call_error = Error::make(
              ErrorCode::Internal,
              "metadata.seekable 为 true，但 reader 不支持 seek");
          return true;
        }
        resolved.metadata = std::move(stream_metadata);
        resolved.stream = std::move(reader);
        return true;
      },
      [&ctx]() { return ctx.stopped(); }, error);

  auto close_result = [&resolved]() {
    if (resolved.stream) {
      resolved.stream->abort();
    }
  };
  if (status == LuaCallStatus::Stopped) {
    close_result();
    return Result<ResolvedStream>::failure(
        annotate(stopped_error(ctx)));
  }
  if (status == LuaCallStatus::Error) {
    close_result();
    return Result<ResolvedStream>::failure(annotate(Error::make(
        ErrorCode::Internal,
        error.empty() ? "Lua resolve_playback 调用失败" : error)));
  }
  if (script_error.has_value()) {
    close_result();
    return Result<ResolvedStream>::failure(annotate(*script_error));
  }
  if (call_error.has_value()) {
    close_result();
    return Result<ResolvedStream>::failure(annotate(*call_error));
  }
  return Result<ResolvedStream>::success(std::move(resolved));
}

} // namespace musicd::plugin
