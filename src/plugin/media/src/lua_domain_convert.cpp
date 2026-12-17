#include "lua_domain_convert.h"

#include <sol/utility/is_integer.hpp>

#include <limits>
#include <string>
#include <utility>

namespace musicd::plugin::lua_domain_convert {

bool is_nil(const sol::object &value) {
  return value.get_type() == sol::type::nil ||
         value.get_type() == sol::type::lua_nil;
}

bool fail(std::string &error, std::string message) {
  error = std::move(message);
  return false;
}

bool read_string(const sol::object &value, const char *name,
                 std::string &out, std::string &error) {
  if (is_nil(value)) {
    out.clear();
    return true;
  }
  if (value.get_type() != sol::type::string) {
    return fail(error, std::string(name) + " 必须是字符串");
  }
  out = value.as<std::string>();
  return true;
}

bool read_required_string(const sol::object &value, const char *name,
                          std::string &out, std::string &error) {
  if (is_nil(value)) {
    return fail(error, std::string(name) + " 是必填字段");
  }
  return read_string(value, name, out, error);
}

bool read_bool(const sol::object &value, const char *name, bool &out,
               std::string &error) {
  if (is_nil(value)) {
    // 保留调用方设定的默认值（例如 Track.playable 默认 true）。
    return true;
  }
  if (value.get_type() != sol::type::boolean) {
    return fail(error, std::string(name) + " 必须是布尔值");
  }
  out = value.as<bool>();
  return true;
}

bool read_int(const sol::object &value, const char *name, int &out,
              std::string &error) {
  if (is_nil(value)) {
    out = 0;
    return true;
  }
  if (!sol::utility::is_integer(value)) {
    return fail(error, std::string(name) + " 必须是整数");
  }
  const lua_Integer number = value.as<lua_Integer>();
  if (number < std::numeric_limits<int>::min() ||
      number > std::numeric_limits<int>::max()) {
    return fail(error, std::string(name) + " 超出整数范围");
  }
  out = static_cast<int>(number);
  return true;
}

bool read_int64(const sol::object &value, const char *name,
                std::int64_t &out, std::string &error) {
  if (is_nil(value)) {
    out = 0;
    return true;
  }
  if (!sol::utility::is_integer(value)) {
    return fail(error, std::string(name) + " 必须是整数");
  }
  out = static_cast<std::int64_t>(value.as<lua_Integer>());
  return true;
}

bool read_optional_int(const sol::object &value, const char *name,
                       std::optional<int> &out, std::string &error) {
  if (is_nil(value)) {
    out.reset();
    return true;
  }
  int parsed = 0;
  if (!read_int(value, name, parsed, error)) {
    return false;
  }
  out = parsed;
  return true;
}

bool read_optional_int64(const sol::object &value, const char *name,
                         std::optional<std::int64_t> &out,
                         std::string &error) {
  if (is_nil(value)) {
    out.reset();
    return true;
  }
  std::int64_t parsed = 0;
  if (!read_int64(value, name, parsed, error)) {
    return false;
  }
  out = parsed;
  return true;
}

bool read_optional_string(const sol::object &value, const char *name,
                          std::optional<std::string> &out,
                          std::string &error) {
  if (is_nil(value)) {
    out.reset();
    return true;
  }
  if (value.get_type() != sol::type::string) {
    return fail(error, std::string(name) + " 必须是字符串");
  }
  out = value.as<std::string>();
  return true;
}

bool read_optional_bool(const sol::object &value, const char *name,
                        std::optional<bool> &out, std::string &error) {
  if (is_nil(value)) {
    out.reset();
    return true;
  }
  if (value.get_type() != sol::type::boolean) {
    return fail(error, std::string(name) + " 必须是布尔值");
  }
  out = value.as<bool>();
  return true;
}

using ArrayReader =
    std::function<bool(const sol::object &, std::string &)>;

bool read_array(const sol::object &value, const char *name,
                const ArrayReader &read_item, std::string &error) {
  if (is_nil(value)) {
    return true;
  }
  if (value.get_type() != sol::type::table) {
    return fail(error, std::string(name) + " 必须是数组");
  }
  const sol::table array = value.as<sol::table>();
  const std::size_t count = array.size();
  for (std::size_t i = 1; i <= count; ++i) {
    const sol::object item = array.get<sol::object>(i);
    if (is_nil(item)) {
      return fail(error, std::string(name) + " 不能包含空洞");
    }
    if (!read_item(item, error)) {
      return false;
    }
  }
  return true;
}

bool read_string_array(const sol::object &value, const char *name,
                       std::vector<std::string> &out, std::string &error) {
  out.clear();
  return read_array(
      value, name,
      [&out, name](const sol::object &item, std::string &read_error) {
        if (item.get_type() != sol::type::string) {
          return fail(read_error,
                      std::string(name) + " 的元素必须是字符串");
        }
        out.push_back(item.as<std::string>());
        return true;
      },
      error);
}

bool read_ref(const sol::object &value, const char *name,
              const std::string &library_id,
              std::optional<EntityType> expected_type, SourceRef &out,
              std::string &error) {
  if (value.get_type() != sol::type::table) {
    return fail(error, std::string(name) + " 必须是 ref 表");
  }
  const sol::table table = value.as<sol::table>();

  std::string ref_library;
  if (!read_string(table.get<sol::object>("library_id"),
                   "ref.library_id", ref_library, error)) {
    return false;
  }
  if (ref_library.empty()) {
    return fail(error, std::string(name) + ".library_id 不能为空");
  }
  if (ref_library != library_id) {
    return fail(error,
                std::string(name) + ".library_id 与本插件注册的库不一致");
  }

  std::string type_text;
  if (!read_string(table.get<sol::object>("entity_type"), "ref.entity_type",
                   type_text, error)) {
    return false;
  }
  const std::optional<EntityType> type = parse_entity_type(type_text);
  if (!type) {
    return fail(error, std::string(name) + ".entity_type 非法");
  }
  if (expected_type && *type != *expected_type) {
    return fail(error, std::string(name) + ".entity_type 与调用不匹配");
  }

  std::string entity_id;
  if (!read_string(table.get<sol::object>("entity_id"), "ref.entity_id",
                   entity_id, error)) {
    return false;
  }
  if (entity_id.empty()) {
    return fail(error, std::string(name) + ".entity_id 不能为空");
  }

  out = SourceRef{ref_library, *type, entity_id};
  return true;
}

bool read_artwork(const sol::object &value, const std::string &library_id,
                  std::optional<ArtworkRef> &out, std::string &error) {
  if (is_nil(value)) {
    out.reset();
    return true;
  }
  if (value.get_type() != sol::type::table) {
    return fail(error, "artwork 必须是表");
  }
  const sol::table table = value.as<sol::table>();
  ArtworkRef artwork;
  if (!read_ref(table.get<sol::object>("owner"), "artwork.owner", library_id,
                std::nullopt, artwork.owner, error)) {
    return false;
  }
  if (!read_string(table.get<sol::object>("kind"), "artwork.kind",
                   artwork.kind, error)) {
    return false;
  }
  if (artwork.kind.empty()) {
    artwork.kind = "primary";
  }
  if (!read_optional_int(table.get<sol::object>("width"), "artwork.width",
                         artwork.width, error)) {
    return false;
  }
  if (!read_optional_int(table.get<sol::object>("height"), "artwork.height",
                         artwork.height, error)) {
    return false;
  }
  out = std::move(artwork);
  return true;
}

bool read_artist_links(const sol::object &value, const std::string &library_id,
                       std::vector<ArtistLink> &out, std::string &error) {
  out.clear();
  return read_array(
      value, "artists",
      [&out, &library_id](const sol::object &item, std::string &read_error) {
        if (item.get_type() != sol::type::table) {
          return fail(read_error, "artist link 必须是表");
        }
        const sol::table table = item.as<sol::table>();
        ArtistLink link;
        if (!read_ref(table.get<sol::object>("ref"), "artist.ref", library_id,
                      EntityType::Artist, link.ref, read_error)) {
          return false;
        }
        if (!read_string(table.get<sol::object>("name"), "artist.name",
                         link.name, read_error)) {
          return false;
        }
        out.push_back(std::move(link));
        return true;
      },
      error);
}

bool read_album_artist_links(const sol::object &value,
                             const std::string &library_id,
                             std::vector<AlbumArtistLink> &out,
                             std::string &error) {
  out.clear();
  return read_array(
      value, "album_artists",
      [&out, &library_id](const sol::object &item,
                          std::string &read_error) {
        if (item.get_type() != sol::type::table) {
          return fail(read_error, "album_artist link 必须是表");
        }
        const sol::table table = item.as<sol::table>();
        AlbumArtistLink link;
        if (!read_ref(table.get<sol::object>("ref"), "album_artist.ref",
                      library_id, EntityType::AlbumArtist, link.ref,
                      read_error)) {
          return false;
        }
        if (!read_string(table.get<sol::object>("name"), "album_artist.name",
                         link.name, read_error)) {
          return false;
        }
        out.push_back(std::move(link));
        return true;
      },
      error);
}

RestrictionCode parse_restriction_code(const std::string &text) {
  if (text == "auth_required") {
    return RestrictionCode::AuthRequired;
  }
  if (text == "permission_denied") {
    return RestrictionCode::PermissionDenied;
  }
  if (text == "region_blocked") {
    return RestrictionCode::RegionBlocked;
  }
  if (text == "vip_required") {
    return RestrictionCode::VipRequired;
  }
  if (text == "copyright_unavailable") {
    return RestrictionCode::CopyrightUnavailable;
  }
  if (text == "account_restricted") {
    return RestrictionCode::AccountRestricted;
  }
  if (text == "age_restricted") {
    return RestrictionCode::AgeRestricted;
  }
  if (text == "quality_unavailable") {
    return RestrictionCode::QualityUnavailable;
  }
  return RestrictionCode::Unknown;
}

bool read_restrictions(const sol::object &value,
                       std::vector<Restriction> &out, std::string &error) {
  out.clear();
  return read_array(
      value, "restrictions",
      [&out](const sol::object &item, std::string &read_error) {
        if (item.get_type() != sol::type::table) {
          return fail(read_error, "restriction 必须是表");
        }
        const sol::table table = item.as<sol::table>();
        std::string code;
        if (!read_string(table.get<sol::object>("code"), "restriction.code",
                         code, read_error)) {
          return false;
        }
        Restriction restriction;
        restriction.code = parse_restriction_code(code);
        if (!read_string(table.get<sol::object>("message"),
                         "restriction.message", restriction.message,
                         read_error)) {
          return false;
        }
        out.push_back(std::move(restriction));
        return true;
      },
      error);
}

bool read_stream_metadata_fields(const sol::object &value,
                                 StreamMetadataFields &out,
                                 std::string &error) {
  out = StreamMetadataFields{};
  if (value.get_type() != sol::type::table) {
    return fail(error, "metadata 必须是表");
  }
  const sol::table table = value.as<sol::table>();

  if (!read_optional_string(table.get<sol::object>("mime_type"),
                            "metadata.mime_type", out.mime_type, error)) {
    return false;
  }
  if (!read_optional_int64(table.get<sol::object>("size_bytes"),
                           "metadata.size_bytes", out.size_bytes, error)) {
    return false;
  }
  if (out.size_bytes && *out.size_bytes < -1) {
    return fail(error, "metadata.size_bytes 必须 >= -1");
  }
  if (!read_optional_bool(table.get<sol::object>("seekable"),
                          "metadata.seekable", out.seekable, error)) {
    return false;
  }
  if (!read_optional_string(table.get<sol::object>("etag"), "metadata.etag",
                            out.etag, error)) {
    return false;
  }
  if (!read_int(table.get<sol::object>("bitrate_kbps"),
                "metadata.bitrate_kbps", out.bitrate_kbps, error)) {
    return false;
  }
  if (out.bitrate_kbps < 0) {
    return fail(error, "metadata.bitrate_kbps 必须 >= 0");
  }
  if (!read_string(table.get<sol::object>("quality"), "metadata.quality",
                   out.quality, error)) {
    return false;
  }
  if (!read_restrictions(table.get<sol::object>("restrictions"),
                         out.restrictions, error)) {
    return false;
  }
  return true;
}

bool read_user_data(const sol::object &value, UserData &out,
                    std::string &error) {
  out = UserData{};
  if (is_nil(value)) {
    return true;
  }
  if (value.get_type() != sol::type::table) {
    return fail(error, "user_data 必须是表");
  }
  const sol::table table = value.as<sol::table>();
  if (!read_int(table.get<sol::object>("play_count"), "user_data.play_count",
                out.play_count, error)) {
    return false;
  }
  if (!read_string(table.get<sol::object>("last_played"),
                   "user_data.last_played", out.last_played, error)) {
    return false;
  }
  if (!read_int(table.get<sol::object>("rating"), "user_data.rating",
                out.rating, error)) {
    return false;
  }
  if (!read_string(table.get<sol::object>("added_at"), "user_data.added_at",
                   out.added_at, error)) {
    return false;
  }
  return true;
}

bool read_audio(const sol::object &value, AudioInfo &out,
                std::string &error) {
  out = AudioInfo{};
  if (is_nil(value)) {
    return true;
  }
  if (value.get_type() != sol::type::table) {
    return fail(error, "audio 必须是表");
  }
  const sol::table table = value.as<sol::table>();
  if (!read_optional_int(table.get<sol::object>("bitrate_kbps"),
                         "audio.bitrate_kbps", out.bitrate_kbps, error)) {
    return false;
  }
  if (!read_optional_int(table.get<sol::object>("sample_rate"),
                         "audio.sample_rate", out.sample_rate, error)) {
    return false;
  }
  if (!read_optional_int(table.get<sol::object>("channels"),
                         "audio.channels", out.channels, error)) {
    return false;
  }
  if (!read_string(table.get<sol::object>("format"), "audio.format",
                   out.format, error)) {
    return false;
  }
  if (!read_optional_int64(table.get<sol::object>("size_bytes"),
                           "audio.size_bytes", out.size_bytes, error)) {
    return false;
  }
  return true;
}

bool read_track(const sol::object &value, const std::string &library_id,
                Track &out, std::string &error) {
  if (value.get_type() != sol::type::table) {
    return fail(error, "track 必须是表");
  }
  const sol::table table = value.as<sol::table>();
  Track track;

  if (!read_ref(table.get<sol::object>("ref"), "track.ref", library_id,
                EntityType::Track, track.ref, error)) {
    return false;
  }
  if (!read_required_string(table.get<sol::object>("title"),
                            "track.title", track.title, error)) {
    return false;
  }
  if (!read_string_array(table.get<sol::object>("translations"),
                         "track.translations", track.translations, error)) {
    return false;
  }
  if (!read_string_array(table.get<sol::object>("notes"), "track.notes",
                         track.notes, error)) {
    return false;
  }
  if (!read_artist_links(table.get<sol::object>("artists"), library_id,
                         track.artists, error)) {
    return false;
  }
  if (!read_album_artist_links(table.get<sol::object>("album_artists"),
                               library_id, track.album_artists, error)) {
    return false;
  }

  const sol::object album_value = table.get<sol::object>("album");
  if (!is_nil(album_value)) {
    if (album_value.get_type() != sol::type::table) {
      return fail(error, "track.album 必须是表");
    }
    const sol::table album_table = album_value.as<sol::table>();
    AlbumLink album;
    if (!read_ref(album_table.get<sol::object>("ref"), "track.album.ref",
                  library_id, EntityType::Album, album.ref, error)) {
      return false;
    }
    if (!read_string(album_table.get<sol::object>("title"),
                     "track.album.title", album.title, error)) {
      return false;
    }
    track.album = std::move(album);
  }

  if (!read_optional_string(table.get<sol::object>("date"), "track.date",
                            track.date, error)) {
    return false;
  }
  if (!read_optional_int64(table.get<sol::object>("duration_ms"),
                           "track.duration_ms", track.duration_ms, error)) {
    return false;
  }
  if (!read_optional_int(table.get<sol::object>("track_no"), "track.track_no",
                         track.track_no, error)) {
    return false;
  }
  if (!read_optional_int(table.get<sol::object>("disc_no"), "track.disc_no",
                         track.disc_no, error)) {
    return false;
  }
  if (!read_optional_int(table.get<sol::object>("year"), "track.year",
                         track.year, error)) {
    return false;
  }
  if (!read_string_array(table.get<sol::object>("genres"), "track.genres",
                         track.genres, error)) {
    return false;
  }
  if (!read_artwork(table.get<sol::object>("artwork"), library_id,
                    track.artwork, error)) {
    return false;
  }
  if (!read_bool(table.get<sol::object>("lyrics_available"),
                 "track.lyrics_available", track.lyrics_available, error)) {
    return false;
  }
  track.playable = true;
  if (!read_bool(table.get<sol::object>("playable"), "track.playable",
                 track.playable, error)) {
    return false;
  }
  if (!read_restrictions(table.get<sol::object>("restrictions"),
                         track.restrictions, error)) {
    return false;
  }
  if (!read_user_data(table.get<sol::object>("user_data"), track.user_data,
                      error)) {
    return false;
  }
  if (!read_audio(table.get<sol::object>("audio"), track.audio, error)) {
    return false;
  }

  out = std::move(track);
  return true;
}

bool read_album(const sol::object &value, const std::string &library_id,
                Album &out, std::string &error) {
  if (value.get_type() != sol::type::table) {
    return fail(error, "album 必须是表");
  }
  const sol::table table = value.as<sol::table>();
  Album album;
  if (!read_ref(table.get<sol::object>("ref"), "album.ref", library_id,
                EntityType::Album, album.ref, error)) {
    return false;
  }
  if (!read_required_string(table.get<sol::object>("title"),
                            "album.title", album.title, error)) {
    return false;
  }
  if (!read_album_artist_links(table.get<sol::object>("artists"), library_id,
                               album.artists, error)) {
    return false;
  }
  if (!read_optional_string(table.get<sol::object>("date"), "album.date",
                            album.date, error)) {
    return false;
  }
  if (!read_optional_int(table.get<sol::object>("year"), "album.year",
                         album.year, error)) {
    return false;
  }
  if (!read_string_array(table.get<sol::object>("genres"), "album.genres",
                         album.genres, error)) {
    return false;
  }
  if (!read_artwork(table.get<sol::object>("artwork"), library_id,
                    album.artwork, error)) {
    return false;
  }
  out = std::move(album);
  return true;
}

bool read_artist(const sol::object &value, const std::string &library_id,
                 Artist &out, std::string &error) {
  if (value.get_type() != sol::type::table) {
    return fail(error, "artist 必须是表");
  }
  const sol::table table = value.as<sol::table>();
  Artist artist;
  if (!read_ref(table.get<sol::object>("ref"), "artist.ref", library_id,
                EntityType::Artist, artist.ref, error)) {
    return false;
  }
  if (!read_required_string(table.get<sol::object>("name"), "artist.name",
                            artist.name, error)) {
    return false;
  }
  if (!read_string(table.get<sol::object>("sort_name"), "artist.sort_name",
                   artist.sort_name, error)) {
    return false;
  }
  if (!read_artwork(table.get<sol::object>("artwork"), library_id,
                    artist.artwork, error)) {
    return false;
  }
  out = std::move(artist);
  return true;
}

template <typename T>
using ItemReader =
    std::function<bool(const sol::object &, T &, std::string &)>;

template <typename T>
bool read_page(const sol::object &value, const char *name,
               const ItemReader<T> &read_item, Page<T> &out,
               std::string &error) {
  if (value.get_type() != sol::type::table) {
    return fail(error, std::string(name) + " 必须是分页表");
  }
  const sol::table table = value.as<sol::table>();

  out.items.clear();
  const sol::object items_value = table.get<sol::object>("items");
  if (!is_nil(items_value)) {
    if (items_value.get_type() != sol::type::table) {
      return fail(error, std::string(name) + ".items 必须是数组");
    }
    const sol::table items = items_value.as<sol::table>();
    const std::size_t count = items.size();
    for (std::size_t i = 1; i <= count; ++i) {
      const sol::object item = items.get<sol::object>(i);
      if (is_nil(item)) {
        return fail(error, std::string(name) + ".items 不能包含空洞");
      }
      T parsed;
      if (!read_item(item, parsed, error)) {
        return false;
      }
      out.items.push_back(std::move(parsed));
    }
  }

  const sol::object cursor = table.get<sol::object>("next_cursor");
  if (!is_nil(cursor)) {
    if (cursor.get_type() != sol::type::string) {
      return fail(error, std::string(name) + ".next_cursor 必须是字符串");
    }
    out.next_cursor = cursor.as<std::string>();
  } else {
    out.next_cursor.reset();
  }
  if (!read_bool(table.get<sol::object>("has_more"),
                 "has_more", out.has_more, error)) {
    return false;
  }
  return true;
}

ErrorCode parse_error_code(const std::string &text) {
  if (text == "invalid_request") {
    return ErrorCode::InvalidRequest;
  }
  if (text == "not_found") {
    return ErrorCode::NotFound;
  }
  if (text == "auth_required") {
    return ErrorCode::AuthRequired;
  }
  if (text == "permission_denied") {
    return ErrorCode::PermissionDenied;
  }
  if (text == "unsupported") {
    return ErrorCode::Unsupported;
  }
  if (text == "provider_unavailable") {
    return ErrorCode::ProviderUnavailable;
  }
  if (text == "timeout") {
    return ErrorCode::Timeout;
  }
  if (text == "rate_limited") {
    return ErrorCode::RateLimited;
  }
  if (text == "playback_expired") {
    return ErrorCode::PlaybackExpired;
  }
  if (text == "conflict") {
    return ErrorCode::Conflict;
  }
  if (text == "cancelled") {
    return ErrorCode::Cancelled;
  }
  return ErrorCode::Internal;
}

bool read_script_error(const sol::object &value, Error &out,
                       std::string &error) {
  if (value.get_type() != sol::type::table) {
    return fail(error, "错误返回值必须是表");
  }
  const sol::table table = value.as<sol::table>();
  std::string code;
  if (!read_string(table.get<sol::object>("code"), "error.code", code,
                   error)) {
    return false;
  }
  Error parsed = Error::make(parse_error_code(code), "");
  if (!read_string(table.get<sol::object>("message"), "error.message",
                   parsed.message, error)) {
    return false;
  }
  if (!read_bool(table.get<sol::object>("retryable"), "error.retryable",
                 parsed.retryable, error)) {
    return false;
  }
  out = std::move(parsed);
  return true;
}

// 读取单值结果：成功时 value 指向表；脚本返回 nil, err 时 script_error 有值。
bool read_call_result(sol::state_view lua, int result_count, const char *method,
                      std::optional<Error> &script_error,
                      std::optional<sol::object> &value,
                      std::string &error) {
  script_error.reset();
  value.reset();
  if (result_count <= 0) {
    return fail(error, std::string(method) + " 没有返回值");
  }
  const sol::object first = sol::stack::get<sol::object>(lua, 1);
  if (is_nil(first)) {
    if (result_count < 2) {
      return fail(error,
                  std::string(method) + " 返回 nil 但没有错误信息");
    }
    Error parsed;
    if (!read_script_error(sol::stack::get<sol::object>(lua, 2), parsed,
                           error)) {
      return false;
    }
    script_error = std::move(parsed);
    return true;
  }
  if (first.get_type() != sol::type::table) {
    return fail(error,
                std::string(method) + " 必须返回表或 nil, err");
  }
  value = first;
  return true;
}

bool read_batch(const sol::object &value, const std::vector<TrackRef> &refs,
                const std::string &library_id, const char *capability,
                std::vector<TrackBatchItem> &out, std::string &error) {
  if (value.get_type() != sol::type::table) {
    return fail(error, "get_tracks 返回值必须是数组");
  }
  const sol::table table = value.as<sol::table>();
  if (table.size() != refs.size()) {
    return fail(error, "get_tracks 返回项数与请求的 ref 数量不一致");
  }

  out.clear();
  out.reserve(refs.size());
  for (std::size_t i = 1; i <= refs.size(); ++i) {
    const sol::object item_value = table.get<sol::object>(i);
    if (item_value.get_type() != sol::type::table) {
      return fail(error, "get_tracks 的每一项必须是表");
    }
    const sol::table item = item_value.as<sol::table>();
    const sol::object track_value = item.get<sol::object>("track");
    const sol::object error_value = item.get<sol::object>("error");
    const bool has_track = !is_nil(track_value);
    const bool has_error = !is_nil(error_value);
    if (has_track == has_error) {
      return fail(error,
                  "get_tracks 的每一项必须且只能包含 track 或 error");
    }
    if (has_track) {
      Track track;
      if (!read_track(track_value, library_id, track, error)) {
        return false;
      }
      if (!(track.ref == refs[i - 1])) {
        return fail(error, "get_tracks 返回的 track.ref 与请求不一致");
      }
      out.push_back(TrackBatchItem::success(std::move(track)));
    } else {
      Error item_error;
      if (!read_script_error(error_value, item_error, error)) {
        return false;
      }
      item_error.library_id = library_id;
      item_error.capability = capability;
      out.push_back(TrackBatchItem::failure(std::move(item_error)));
    }
  }
  return true;
}

sol::table make_ref_table(sol::state_view lua, const SourceRef &ref) {
  sol::table table = lua.create_table();
  table["library_id"] = ref.library_id;
  table["entity_type"] = std::string(entity_type_name(ref.entity_type));
  table["entity_id"] = ref.entity_id;
  return table;
}

sol::table make_artwork_table(sol::state_view lua, const ArtworkRef &artwork) {
  sol::table table = lua.create_table();
  table["owner"] = make_ref_table(lua, artwork.owner);
  table["kind"] = artwork.kind;
  if (artwork.width.has_value()) {
    table["width"] = *artwork.width;
  }
  if (artwork.height.has_value()) {
    table["height"] = *artwork.height;
  }
  return table;
}

sol::table make_ctx_table(sol::state_view lua, const CallContext &ctx) {
  sol::table table = lua.create_table();
  const std::shared_ptr<RequestCancel> cancel = ctx.cancel;
  table.set_function("cancelled", [cancel]() {
    return cancel != nullptr && cancel->should_stop();
  });
  if (ctx.deadline_ms().has_value()) {
    table["deadline_ms"] = *ctx.deadline_ms();
  }
  table["locale"] = ctx.locale;
  return table;
}

sol::table make_page_table(sol::state_view lua, const PageRequest &page) {
  sol::table table = lua.create_table();
  if (page.cursor.has_value()) {
    table["cursor"] = *page.cursor;
  }
  table["limit"] = page.limit;
  table["offset"] = page.offset;
  return table;
}

sol::table make_search_query_table(sol::state_view lua,
                                   const std::string &library_id,
                                   const SearchQuery &query) {
  sol::table table = lua.create_table();
  table["text"] = query.text;
  table["library_id"] = library_id;

  sol::table types = lua.create_table();
  if (query.types.empty()) {
    types[1] = "track";
    types[2] = "album";
    types[3] = "artist";
  } else {
    std::size_t index = 1;
    for (const EntityType type : query.types) {
      types[index++] = std::string(entity_type_name(type));
    }
  }
  table["types"] = types;

  sol::table artists = lua.create_table();
  for (std::size_t i = 0; i < query.artists.size(); ++i) {
    artists[i + 1] = query.artists[i];
  }
  table["artists"] = artists;

  sol::table album_artists = lua.create_table();
  for (std::size_t i = 0; i < query.album_artists.size(); ++i) {
    album_artists[i + 1] = query.album_artists[i];
  }
  table["album_artists"] = album_artists;

  table["limit"] = query.page.limit;
  table["offset"] = query.page.offset;
  if (query.page.cursor.has_value()) {
    table["cursor"] = *query.page.cursor;
  }
  if (query.locale.has_value()) {
    table["locale"] = *query.locale;
  }
  table["include_unplayable"] = query.include_unplayable;
  return table;
}

void invalid_ref(std::string &error, const char *method) {
  error = std::string(method) + " 的 ref 不属于本库或类型不匹配";
}

Error stopped_error(const CallContext &ctx) {
  if (ctx.stopped()) {
    return ctx.stop_error();
  }
  return Error::make(ErrorCode::ProviderUnavailable, "插件已关闭");
}

bool read_playlist(const sol::object &value, const std::string &library_id,
                   Playlist &out, std::string &error) {
  if (value.get_type() != sol::type::table) {
    return fail(error, "playlist 必须是表");
  }
  const sol::table table = value.as<sol::table>();
  Playlist playlist;
  if (!read_ref(table.get<sol::object>("ref"), "playlist.ref", library_id,
                EntityType::Playlist, playlist.ref, error)) {
    return false;
  }
  if (!read_required_string(table.get<sol::object>("name"), "playlist.name",
                            playlist.name, error)) {
    return false;
  }
  if (!read_string(table.get<sol::object>("description"),
                   "playlist.description", playlist.description, error)) {
    return false;
  }
  playlist.tracks.clear();
  const sol::object tracks_value = table.get<sol::object>("tracks");
  if (!is_nil(tracks_value)) {
    if (tracks_value.get_type() != sol::type::table) {
      return fail(error, "playlist.tracks 必须是数组");
    }
    const sol::table tracks = tracks_value.as<sol::table>();
    const std::size_t count = tracks.size();
    for (std::size_t i = 1; i <= count; ++i) {
      const sol::object item = tracks.get<sol::object>(i);
      if (is_nil(item)) {
        return fail(error, "playlist.tracks 不能包含空洞");
      }
      Track track;
      if (!read_track(item, library_id, track, error)) {
        return false;
      }
      playlist.tracks.push_back(std::move(track));
    }
  }
  out = std::move(playlist);
  return true;
}

namespace {

bool parse_lyrics_mode(const std::string &name, LyricsMode &mode) {
  if (name == "word_synced") {
    mode = LyricsMode::WordSynced;
  } else if (name == "line_synced") {
    mode = LyricsMode::LineSynced;
  } else if (name == "unsynced") {
    mode = LyricsMode::Unsynced;
  } else if (name == "has_translation") {
    mode = LyricsMode::HasTranslation;
  } else if (name == "has_romanization") {
    mode = LyricsMode::HasRomanization;
  } else if (name == "has_background") {
    mode = LyricsMode::HasBackground;
  } else {
    return false;
  }
  return true;
}

bool read_lyrics_children(const sol::object &value, const char *path,
                          std::vector<LyricItem> &out, std::string &error);

bool read_lyrics_item(const sol::object &value, const char *path,
                      LyricItem &out, std::string &error) {
  if (value.get_type() != sol::type::table) {
    return fail(error, std::string(path) + " 必须是表");
  }
  const sol::table table = value.as<sol::table>();
  std::string kind_name;
  if (!read_required_string(table.get<sol::object>("kind"),
                            "lyrics item.kind", kind_name, error)) {
    return false;
  }
  if (kind_name == "text") {
    out.kind = LyricItemKind::Text;
  } else if (kind_name == "word") {
    out.kind = LyricItemKind::Word;
  } else if (kind_name == "ruby") {
    out.kind = LyricItemKind::Ruby;
  } else if (kind_name == "background") {
    out.kind = LyricItemKind::Background;
  } else if (kind_name == "translation") {
    out.kind = LyricItemKind::Translation;
  } else if (kind_name == "romanization") {
    out.kind = LyricItemKind::Romanization;
  } else {
    return fail(error, "未知的歌词项 kind: " + kind_name);
  }
  if (!read_optional_int64(table.get<sol::object>("start_ms"),
                           "lyrics item.start_ms", out.start_ms, error)) {
    return false;
  }
  if (!read_optional_int64(table.get<sol::object>("end_ms"),
                           "lyrics item.end_ms", out.end_ms, error)) {
    return false;
  }
  if (!read_optional_string(table.get<sol::object>("lang"),
                            "lyrics item.lang", out.lang, error)) {
    return false;
  }

  switch (out.kind) {
  case LyricItemKind::Text:
    if (!read_required_string(table.get<sol::object>("text"),
                              "lyrics item.text", out.text, error)) {
      return false;
    }
    break;
  case LyricItemKind::Word:
    if (!read_required_string(table.get<sol::object>("text"),
                              "lyrics item.text", out.text, error)) {
      return false;
    }
    if (!out.start_ms.has_value()) {
      return fail(error, "lyrics word.start_ms 是必填字段");
    }
    break;
  case LyricItemKind::Ruby: {
    const sol::object ruby_value = table.get<sol::object>("ruby");
    if (is_nil(ruby_value)) {
      return fail(error, "lyrics ruby.ruby 是必填字段");
    }
    if (ruby_value.get_type() != sol::type::table) {
      return fail(error, "lyrics ruby.ruby 必须是表");
    }
    const sol::table ruby = ruby_value.as<sol::table>();
    if (!read_required_string(ruby.get<sol::object>("base"),
                              "lyrics ruby.base", out.ruby.base, error)) {
      return false;
    }
    const sol::object texts_value = ruby.get<sol::object>("texts");
    if (is_nil(texts_value)) {
      return fail(error, "lyrics ruby.texts 是必填字段");
    }
    if (texts_value.get_type() != sol::type::table) {
      return fail(error, "lyrics ruby.texts 必须是数组");
    }
    if (!read_array(
            texts_value, "lyrics ruby.texts",
            [&out](const sol::object &entry, std::string &item_error) {
              if (entry.get_type() != sol::type::table) {
                return fail(item_error,
                            "lyrics ruby.texts 的元素必须是表");
              }
              const sol::table text_table = entry.as<sol::table>();
              LyricWord word;
              if (!read_required_string(
                      text_table.get<sol::object>("text"),
                      "lyrics ruby.texts[].text", word.text, item_error)) {
                return false;
              }
              std::optional<std::int64_t> start;
              if (!read_optional_int64(
                      text_table.get<sol::object>("start_ms"),
                      "lyrics ruby.texts[].start_ms", start, item_error)) {
                return false;
              }
              if (!start.has_value()) {
                return fail(item_error,
                            "lyrics ruby.texts[].start_ms 是必填字段");
              }
              word.start_ms = *start;
              if (!read_optional_int64(
                      text_table.get<sol::object>("end_ms"),
                      "lyrics ruby.texts[].end_ms", word.end_ms, item_error)) {
                return false;
              }
              out.ruby.texts.push_back(std::move(word));
              return true;
            },
            error)) {
      return false;
    }
    break;
  }
  case LyricItemKind::Background: {
    const sol::object children = table.get<sol::object>("children");
    if (is_nil(children)) {
      return fail(error, "lyrics background.children 是必填字段");
    }
    if (!read_lyrics_children(children, "lyrics background.children",
                              out.children, error)) {
      return false;
    }
    break;
  }
  case LyricItemKind::Translation:
  case LyricItemKind::Romanization:
    if (!read_string(table.get<sol::object>("text"), "lyrics item.text",
                     out.text, error)) {
      return false;
    }
    if (!read_lyrics_children(table.get<sol::object>("children"),
                              "lyrics item.children", out.children, error)) {
      return false;
    }
    break;
  }
  return true;
}

bool read_lyrics_children(const sol::object &value, const char *path,
                          std::vector<LyricItem> &out, std::string &error) {
  if (is_nil(value)) {
    return true;
  }
  if (value.get_type() != sol::type::table) {
    return fail(error, std::string(path) + " 必须是数组");
  }
  return read_array(
      value, path,
      [&out, path](const sol::object &entry, std::string &item_error) {
        if (entry.get_type() != sol::type::table) {
          return fail(item_error, std::string(path) + " 的元素必须是表");
        }
        LyricItem item;
        if (!read_lyrics_item(entry, path, item, item_error)) {
          return false;
        }
        out.push_back(std::move(item));
        return true;
      },
      error);
}

int lyrics_mode_bit(LyricsMode mode) {
  switch (mode) {
  case LyricsMode::WordSynced:
    return 0;
  case LyricsMode::LineSynced:
    return 1;
  case LyricsMode::Unsynced:
    return 2;
  case LyricsMode::HasTranslation:
    return 3;
  case LyricsMode::HasRomanization:
    return 4;
  case LyricsMode::HasBackground:
    return 5;
  }
  return -1;
}

} // namespace

bool read_lyrics(const sol::object &value, Lyrics &out, std::string &error) {
  if (value.get_type() != sol::type::table) {
    return fail(error, "lyrics 必须是表");
  }
  const sol::table table = value.as<sol::table>();
  Lyrics lyrics;

  if (!read_optional_string(table.get<sol::object>("language"),
                            "lyrics.language", lyrics.language, error)) {
    return false;
  }
  if (lyrics.language.has_value() && lyrics.language->empty()) {
    lyrics.language.reset();
  }

  const sol::object modes_value = table.get<sol::object>("modes");
  if (is_nil(modes_value)) {
    return fail(error, "lyrics.modes 是必填字段");
  }
  std::vector<std::string> mode_names;
  if (!read_string_array(modes_value, "lyrics.modes", mode_names, error)) {
    return false;
  }
  int seen_modes = 0;
  bool has_timing_mode = false;
  lyrics.modes.clear();
  for (const std::string &name : mode_names) {
    LyricsMode mode;
    if (!parse_lyrics_mode(name, mode)) {
      return fail(error, "未知的歌词模式: " + name);
    }
    const int bit = lyrics_mode_bit(mode);
    if (bit >= 0 && (seen_modes & (1 << bit)) != 0) {
      return fail(error, "重复的歌词模式: " + name);
    }
    if (bit >= 0) {
      seen_modes |= 1 << bit;
    }
    const bool timing = mode == LyricsMode::WordSynced ||
                        mode == LyricsMode::LineSynced ||
                        mode == LyricsMode::Unsynced;
    if (timing) {
      if (has_timing_mode) {
        return fail(error, "lyrics.modes 必须且只能包含一个时间模式");
      }
      has_timing_mode = true;
    }
    lyrics.modes.push_back(mode);
  }
  if (!has_timing_mode) {
    return fail(error, "lyrics.modes 必须且只能包含一个时间模式");
  }

  const sol::object lines_value = table.get<sol::object>("lines");
  if (is_nil(lines_value)) {
    return fail(error, "lyrics.lines 是必填字段");
  }
  if (lines_value.get_type() != sol::type::table) {
    return fail(error, "lyrics.lines 必须是数组");
  }
  if (!read_array(
          lines_value, "lyrics.lines",
          [&lyrics](const sol::object &entry, std::string &item_error) {
            if (entry.get_type() != sol::type::table) {
              return fail(item_error, "lyrics.lines 的元素必须是表");
            }
            const sol::table line_table = entry.as<sol::table>();
            LyricLine line;
            if (!read_optional_int64(
                    line_table.get<sol::object>("start_ms"),
                    "lyrics.lines[].start_ms", line.start_ms, item_error)) {
              return false;
            }
            if (!read_optional_int64(line_table.get<sol::object>("end_ms"),
                                     "lyrics.lines[].end_ms", line.end_ms,
                                     item_error)) {
              return false;
            }
            const sol::object items_value =
                line_table.get<sol::object>("items");
            if (is_nil(items_value)) {
              return fail(item_error, "lyrics.lines[].items 是必填字段");
            }
            if (items_value.get_type() != sol::type::table) {
              return fail(item_error, "lyrics.lines[].items 必须是数组");
            }
            if (!read_array(
                    items_value, "lyrics.lines[].items",
                    [&line](const sol::object &item_entry,
                            std::string &item_item_error) {
                      if (item_entry.get_type() != sol::type::table) {
                        return fail(
                            item_item_error,
                            "lyrics.lines[].items 的元素必须是表");
                      }
                      LyricItem item;
                      if (!read_lyrics_item(item_entry,
                                            "lyrics.lines[].items[]", item,
                                            item_item_error)) {
                        return false;
                      }
                      line.items.push_back(std::move(item));
                      return true;
                    },
                    item_error)) {
              return false;
            }
            lyrics.lines.push_back(std::move(line));
            return true;
          },
          error)) {
    return false;
  }
  if (lyrics.lines.empty()) {
    return fail(error, "lyrics.lines 不能为空");
  }

  const sol::object plain_value = table.get<sol::object>("plain_text");
  if (!is_nil(plain_value)) {
    std::optional<std::string> plain_text;
    if (!read_optional_string(plain_value, "lyrics.plain_text", plain_text,
                              error)) {
      return false;
    }
    lyrics.plain_text = std::move(plain_text);
  } else {
    std::string plain_text;
    for (std::size_t i = 0; i < lyrics.lines.size(); ++i) {
      if (i > 0) {
        plain_text.push_back('\n');
      }
      plain_text += line_text(lyrics.lines[i]);
    }
    lyrics.plain_text = std::move(plain_text);
  }

  out = std::move(lyrics);
  return true;
}

bool read_search_hit(const sol::object &value, const std::string &library_id,
                     SearchHit &out, std::string &error) {
  if (value.get_type() != sol::type::table) {
    return fail(error, "search hit 必须是表");
  }
  const sol::table table = value.as<sol::table>();
  SearchHit hit;

  std::string kind_text;
  if (!read_required_string(table.get<sol::object>("kind"), "hit.kind",
                            kind_text, error)) {
    return false;
  }
  const std::optional<EntityType> kind = parse_entity_type(kind_text);
  if (!kind) {
    return fail(error, "hit.kind 非法");
  }
  hit.kind = *kind;

  if (!read_ref(table.get<sol::object>("ref"), "hit.ref", library_id, *kind,
                hit.ref, error)) {
    return false;
  }
  if (!read_required_string(table.get<sol::object>("title"), "hit.title",
                            hit.title, error)) {
    return false;
  }
  if (hit.title.empty()) {
    return fail(error, "hit.title 不能为空");
  }
  if (!read_optional_string(table.get<sol::object>("subtitle"),
                            "hit.subtitle", hit.subtitle, error)) {
    return false;
  }
  if (!read_artist_links(table.get<sol::object>("artists"), library_id,
                         hit.artists, error)) {
    return false;
  }
  if (!read_album_artist_links(table.get<sol::object>("album_artists"),
                               library_id, hit.album_artists, error)) {
    return false;
  }

  const sol::object album_value = table.get<sol::object>("album");
  if (!is_nil(album_value)) {
    if (album_value.get_type() != sol::type::table) {
      return fail(error, "hit.album 必须是表");
    }
    const sol::table album_table = album_value.as<sol::table>();
    AlbumLink album;
    if (!read_ref(album_table.get<sol::object>("ref"), "hit.album.ref",
                  library_id, EntityType::Album, album.ref, error)) {
      return false;
    }
    if (!read_string(album_table.get<sol::object>("title"),
                     "hit.album.title", album.title, error)) {
      return false;
    }
    hit.album = std::move(album);
  }

  if (!read_artwork(table.get<sol::object>("artwork"), library_id,
                    hit.artwork, error)) {
    return false;
  }
  if (!read_optional_int64(table.get<sol::object>("duration_ms"),
                           "hit.duration_ms", hit.duration_ms, error)) {
    return false;
  }
  hit.playable = true;
  if (!read_bool(table.get<sol::object>("playable"), "hit.playable",
                 hit.playable, error)) {
    return false;
  }

  out = std::move(hit);
  return true;
}

bool read_info_description(const sol::object &value, std::string &out,
                           std::string &error) {
  if (value.get_type() != sol::type::table) {
    return fail(error, "info 必须是表");
  }
  out.clear();
  const sol::table table = value.as<sol::table>();
  return read_string(table.get<sol::object>("description"),
                     "info.description", out, error);
}

template bool read_page<Track>(const sol::object &, const char *,
                               const ItemReader<Track> &, Page<Track> &,
                               std::string &);
template bool read_page<Album>(const sol::object &, const char *,
                               const ItemReader<Album> &, Page<Album> &,
                               std::string &);
template bool read_page<Playlist>(const sol::object &, const char *,
                                  const ItemReader<Playlist> &,
                                  Page<Playlist> &, std::string &);
template bool read_page<SearchHit>(const sol::object &, const char *,
                                   const ItemReader<SearchHit> &,
                                   Page<SearchHit> &, std::string &);

} // namespace musicd::plugin::lua_domain_convert
