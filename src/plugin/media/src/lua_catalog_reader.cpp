#include "plugin/media/lua_catalog_reader.h"

#include "lua_domain_convert.h"

#include <optional>
#include <string>
#include <utility>

namespace musicd::plugin {
namespace {

using namespace media_library;
using namespace lua_domain_convert;

constexpr const char *kCapability = "catalog_read";

} // namespace

LuaCatalogReader::LuaCatalogReader(std::string library_id,
                                   std::shared_ptr<PluginExecutor> executor,
                                   LuaLibrary::CallbacksPtr callbacks)
    : library_id_(std::move(library_id)), executor_(std::move(executor)),
      callbacks_(std::move(callbacks)) {}

Error LuaCatalogReader::annotate(Error error) const {
  error.library_id = library_id_;
  error.capability = kCapability;
  return error;
}

Result<std::vector<TrackBatchItem>>
LuaCatalogReader::get_tracks(const std::vector<TrackRef> &refs,
                             const CallContext &ctx) {
  if (ctx.stopped()) {
    return Result<std::vector<TrackBatchItem>>::failure(
        annotate(ctx.stop_error()));
  }
  std::string invalid;
  for (const TrackRef &ref : refs) {
    if (ref.library_id != library_id_ ||
        ref.entity_type != EntityType::Track || ref.entity_id.empty()) {
      invalid_ref(invalid, "get_tracks");
      return Result<std::vector<TrackBatchItem>>::failure(
          annotate(Error::make(ErrorCode::InvalidRequest, invalid)));
    }
  }
  if (refs.empty()) {
    return Result<std::vector<TrackBatchItem>>::success({});
  }

  std::vector<TrackBatchItem> items;
  std::optional<Error> script_error;
  std::string error;
  const LuaCallStatus status = executor_->call_lua(
      [this, &refs, &ctx](sol::state_view lua) -> int {
        if (!callbacks_ || !callbacks_->get_tracks.valid()) {
          return -1;
        }
        sol::stack::push(lua, callbacks_->get_tracks);
        sol::table args = lua.create_table();
        for (std::size_t i = 0; i < refs.size(); ++i) {
          args[i + 1] = make_ref_table(lua, refs[i]);
        }
        sol::stack::push(lua, args);
        sol::stack::push(lua, make_ctx_table(lua, ctx));
        return 2;
      },
      [this, &refs, &items, &script_error](sol::state_view lua,
                                           int result_count,
                                           std::string &read_error) {
        std::optional<sol::object> value;
        if (!read_call_result(lua, result_count, "get_tracks", script_error,
                              value, read_error)) {
          return false;
        }
        if (script_error.has_value()) {
          return true;
        }
        return read_batch(*value, refs, library_id_, kCapability, items,
                     read_error);
      },
      [&ctx]() { return ctx.stopped(); }, error);

  if (status == LuaCallStatus::Stopped) {
    return Result<std::vector<TrackBatchItem>>::failure(
        annotate(stopped_error(ctx)));
  }
  if (status == LuaCallStatus::Error) {
    return Result<std::vector<TrackBatchItem>>::failure(annotate(
        Error::make(ErrorCode::Internal,
                    error.empty() ? "Lua get_tracks 调用失败" : error)));
  }
  if (script_error.has_value()) {
    return Result<std::vector<TrackBatchItem>>::failure(
        annotate(*script_error));
  }
  return Result<std::vector<TrackBatchItem>>::success(std::move(items));
}

Result<Album> LuaCatalogReader::get_album(const AlbumRef &ref,
                                          const CallContext &ctx) {
  if (ctx.stopped()) {
    return Result<Album>::failure(annotate(ctx.stop_error()));
  }
  std::string invalid;
  if (ref.library_id != library_id_ || ref.entity_type != EntityType::Album ||
      ref.entity_id.empty()) {
    invalid_ref(invalid, "get_album");
    return Result<Album>::failure(
        annotate(Error::make(ErrorCode::InvalidRequest, invalid)));
  }

  Album album;
  std::optional<Error> script_error;
  std::string error;
  const LuaCallStatus status = executor_->call_lua(
      [this, &ref, &ctx](sol::state_view lua) -> int {
        if (!callbacks_ || !callbacks_->get_album.valid()) {
          return -1;
        }
        sol::stack::push(lua, callbacks_->get_album);
        sol::stack::push(lua, make_ref_table(lua, ref));
        sol::stack::push(lua, make_ctx_table(lua, ctx));
        return 2;
      },
      [this, &ref, &album, &script_error](sol::state_view lua,
                                         int result_count,
                                         std::string &read_error) {
        std::optional<sol::object> value;
        if (!read_call_result(lua, result_count, "get_album", script_error,
                              value, read_error)) {
          return false;
        }
        if (script_error.has_value()) {
          return true;
        }
        if (!read_album(*value, library_id_, album, read_error)) {
          return false;
        }
        if (!(album.ref == ref)) {
          return fail(read_error, "get_album 返回的 ref 与请求不一致");
        }
        return true;
      },
      [&ctx]() { return ctx.stopped(); }, error);

  if (status == LuaCallStatus::Stopped) {
    return Result<Album>::failure(annotate(stopped_error(ctx)));
  }
  if (status == LuaCallStatus::Error) {
    return Result<Album>::failure(annotate(Error::make(
        ErrorCode::Internal,
        error.empty() ? "Lua get_album 调用失败" : error)));
  }
  if (script_error.has_value()) {
    return Result<Album>::failure(annotate(*script_error));
  }
  return Result<Album>::success(std::move(album));
}

Result<Artist> LuaCatalogReader::get_artist(const ArtistRef &ref,
                                            const CallContext &ctx) {
  if (ctx.stopped()) {
    return Result<Artist>::failure(annotate(ctx.stop_error()));
  }
  std::string invalid;
  if (ref.library_id != library_id_ || ref.entity_type != EntityType::Artist ||
      ref.entity_id.empty()) {
    invalid_ref(invalid, "get_artist");
    return Result<Artist>::failure(
        annotate(Error::make(ErrorCode::InvalidRequest, invalid)));
  }

  Artist artist;
  std::optional<Error> script_error;
  std::string error;
  const LuaCallStatus status = executor_->call_lua(
      [this, &ref, &ctx](sol::state_view lua) -> int {
        if (!callbacks_ || !callbacks_->get_artist.valid()) {
          return -1;
        }
        sol::stack::push(lua, callbacks_->get_artist);
        sol::stack::push(lua, make_ref_table(lua, ref));
        sol::stack::push(lua, make_ctx_table(lua, ctx));
        return 2;
      },
      [this, &ref, &artist, &script_error](sol::state_view lua,
                                          int result_count,
                                          std::string &read_error) {
        std::optional<sol::object> value;
        if (!read_call_result(lua, result_count, "get_artist", script_error,
                              value, read_error)) {
          return false;
        }
        if (script_error.has_value()) {
          return true;
        }
        if (!read_artist(*value, library_id_, artist, read_error)) {
          return false;
        }
        if (!(artist.ref == ref)) {
          return fail(read_error, "get_artist 返回的 ref 与请求不一致");
        }
        return true;
      },
      [&ctx]() { return ctx.stopped(); }, error);

  if (status == LuaCallStatus::Stopped) {
    return Result<Artist>::failure(annotate(stopped_error(ctx)));
  }
  if (status == LuaCallStatus::Error) {
    return Result<Artist>::failure(annotate(Error::make(
        ErrorCode::Internal,
        error.empty() ? "Lua get_artist 调用失败" : error)));
  }
  if (script_error.has_value()) {
    return Result<Artist>::failure(annotate(*script_error));
  }
  return Result<Artist>::success(std::move(artist));
}

Result<Page<Track>>
LuaCatalogReader::list_album_tracks(const AlbumRef &ref,
                                    const PageRequest &page,
                                    const CallContext &ctx) {
  if (ctx.stopped()) {
    return Result<Page<Track>>::failure(annotate(ctx.stop_error()));
  }
  std::string invalid;
  if (ref.library_id != library_id_ || ref.entity_type != EntityType::Album ||
      ref.entity_id.empty()) {
    invalid_ref(invalid, "list_album_tracks");
    return Result<Page<Track>>::failure(
        annotate(Error::make(ErrorCode::InvalidRequest, invalid)));
  }

  Page<Track> result;
  std::optional<Error> script_error;
  std::string error;
  const LuaCallStatus status = executor_->call_lua(
      [this, &ref, &page, &ctx](sol::state_view lua) -> int {
        if (!callbacks_ || !callbacks_->list_album_tracks.valid()) {
          return -1;
        }
        sol::stack::push(lua, callbacks_->list_album_tracks);
        sol::stack::push(lua, make_ref_table(lua, ref));
        sol::stack::push(lua, make_page_table(lua, page));
        sol::stack::push(lua, make_ctx_table(lua, ctx));
        return 3;
      },
      [this, &result, &script_error](sol::state_view lua, int result_count,
                                     std::string &read_error) {
        std::optional<sol::object> value;
        if (!read_call_result(lua, result_count, "list_album_tracks",
                              script_error, value, read_error)) {
          return false;
        }
        if (script_error.has_value()) {
          return true;
        }
        return read_page<Track>(
            *value, "list_album_tracks",
            [this](const sol::object &item, Track &out, std::string &err) {
              return read_track(item, library_id_, out, err);
            },
            result, read_error);
      },
      [&ctx]() { return ctx.stopped(); }, error);

  if (status == LuaCallStatus::Stopped) {
    return Result<Page<Track>>::failure(annotate(stopped_error(ctx)));
  }
  if (status == LuaCallStatus::Error) {
    return Result<Page<Track>>::failure(annotate(Error::make(
        ErrorCode::Internal,
        error.empty() ? "Lua list_album_tracks 调用失败" : error)));
  }
  if (script_error.has_value()) {
    return Result<Page<Track>>::failure(annotate(*script_error));
  }
  return Result<Page<Track>>::success(std::move(result));
}

Result<Page<Album>>
LuaCatalogReader::list_artist_albums(const ArtistRef &ref,
                                     const PageRequest &page,
                                     const CallContext &ctx) {
  if (ctx.stopped()) {
    return Result<Page<Album>>::failure(annotate(ctx.stop_error()));
  }
  std::string invalid;
  if (ref.library_id != library_id_ || ref.entity_type != EntityType::Artist ||
      ref.entity_id.empty()) {
    invalid_ref(invalid, "list_artist_albums");
    return Result<Page<Album>>::failure(
        annotate(Error::make(ErrorCode::InvalidRequest, invalid)));
  }

  Page<Album> result;
  std::optional<Error> script_error;
  std::string error;
  const LuaCallStatus status = executor_->call_lua(
      [this, &ref, &page, &ctx](sol::state_view lua) -> int {
        if (!callbacks_ || !callbacks_->list_artist_albums.valid()) {
          return -1;
        }
        sol::stack::push(lua, callbacks_->list_artist_albums);
        sol::stack::push(lua, make_ref_table(lua, ref));
        sol::stack::push(lua, make_page_table(lua, page));
        sol::stack::push(lua, make_ctx_table(lua, ctx));
        return 3;
      },
      [this, &result, &script_error](sol::state_view lua, int result_count,
                                     std::string &read_error) {
        std::optional<sol::object> value;
        if (!read_call_result(lua, result_count, "list_artist_albums",
                              script_error, value, read_error)) {
          return false;
        }
        if (script_error.has_value()) {
          return true;
        }
        return read_page<Album>(
            *value, "list_artist_albums",
            [this](const sol::object &item, Album &out, std::string &err) {
              return read_album(item, library_id_, out, err);
            },
            result, read_error);
      },
      [&ctx]() { return ctx.stopped(); }, error);

  if (status == LuaCallStatus::Stopped) {
    return Result<Page<Album>>::failure(annotate(stopped_error(ctx)));
  }
  if (status == LuaCallStatus::Error) {
    return Result<Page<Album>>::failure(annotate(Error::make(
        ErrorCode::Internal,
        error.empty() ? "Lua list_artist_albums 调用失败" : error)));
  }
  if (script_error.has_value()) {
    return Result<Page<Album>>::failure(annotate(*script_error));
  }
  return Result<Page<Album>>::success(std::move(result));
}

} // namespace musicd::plugin
