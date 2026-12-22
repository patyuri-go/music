#include "plugin/library/library_module.h"

#include "core/error.h"
#include "core/request_cancel.h"
#include "core/task_pool.h"
#include "media/domain.h"
#include "media/library.h"
#include "media/registry.h"
#include "media/source_ref.h"

#include <sol/sol.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace musicd::plugin {

// 嵌套 Impl 的成员定义必须落在外层类所属的 namespace 作用域，
// 因此这里先给出短别名，匿名 namespace 内与成员定义里都直接用 Impl。
using Impl = LibraryRegistryModule::Impl;

namespace {

using media_library::Album;
using media_library::AlbumArtistRef;
using media_library::AlbumCreate;
using media_library::AlbumPatch;
using media_library::AlbumRef;
using media_library::AlbumUpdate;
using media_library::Artist;
using media_library::ArtistCreate;
using media_library::ArtistLink;
using media_library::ArtistPatch;
using media_library::ArtistRef;
using media_library::ArtistUpdate;
using media_library::CallContext;
using media_library::CapabilityId;
using media_library::EntityType;
using media_library::Library;
using media_library::LibraryRegistry;
using media_library::LibraryWriter;
using media_library::Patch;
using media_library::Searcher;
using media_library::SourceRef;
using media_library::Track;
using media_library::TrackCreate;
using media_library::TrackLyricsUpdate;
using media_library::TrackPatch;
using media_library::TrackRef;
using media_library::TrackUpdate;

constexpr const char *kCallMeta = "musicd.library.call";
constexpr const char *kHandleMeta = "musicd.library.handle";
constexpr const char *kContextMeta = "musicd.library.context";

// 结果编码器只在插件 runner 线程执行：工作线程只产出 C++ 值，避免跨线程
// 触碰 Lua 栈。
using Encoder = std::function<void(sol::state_view)>;
using PendingPtr = std::shared_ptr<class PendingCall>;

template <typename T> void push_value(sol::state_view view, T value) {
  sol::stack::push(view.lua_state(), sol::make_object(view, std::move(value)));
}

void push_nil(sol::state_view view) {
  sol::stack::push(view.lua_state(), sol::nil);
}

int push_error(lua_State *L, const Error &error) {
  sol::state_view view(L);
  sol::table table = view.create_table(0, 4);
  table["code"] = std::string(error_code_name(error.code));
  table["message"] = error.message;
  if (error.retryable) {
    table["retryable"] = true;
  }
  if (error.retry_after.has_value()) {
    table["retry_after"] = *error.retry_after;
  }
  lua_pushnil(L);
  sol::stack::push(L, table);
  return 2;
}

int reject_code(lua_State *L, ErrorCode code, std::string message,
                bool retryable = false) {
  Error error = Error::make(code, std::move(message));
  error.retryable = retryable;
  return push_error(L, error);
}

Error cancelled_error() {
  return Error::make(ErrorCode::Cancelled, "库操作已取消");
}

Error unavailable_error(std::string message) {
  Error error = Error::make(ErrorCode::ProviderUnavailable, std::move(message));
  error.retryable = true;
  return error;
}

Error unsupported_error(std::string message, std::string capability = {}) {
  Error error = Error::make(ErrorCode::Unsupported, std::move(message));
  error.capability = std::move(capability);
  return error;
}

std::string capability_wire(CapabilityId id) {
  return std::string(media_library::capability_name(id));
}

// ---------------------------------------------------------------------------
// 基础值解析

bool is_nil(const sol::object &value) {
  return !value.valid() || value.get_type() == sol::type::nil;
}

bool is_false(const sol::object &value) {
  return value.get_type() == sol::type::boolean && !value.as<bool>();
}

bool read_string(const sol::object &value, std::string &out) {
  if (value.get_type() != sol::type::string) {
    return false;
  }
  out = value.as<std::string>();
  return true;
}

bool read_int(const sol::object &value, std::int64_t &out) {
  if (value.get_type() != sol::type::number) {
    return false;
  }
  const double raw = value.as<double>();
  if (!std::isfinite(raw) || std::floor(raw) != raw) {
    return false;
  }
  if (raw < -9.0e18 || raw > 9.0e18) {
    return false;
  }
  out = static_cast<std::int64_t>(raw);
  return true;
}

bool read_required_int(const sol::table &table, const char *key,
                       std::int64_t &out, std::string &error,
                       const std::string &prefix) {
  if (!read_int(table[key], out)) {
    error = prefix + key + " 必须是整数";
    return false;
  }
  if (out < 0) {
    error = prefix + key + " 不能为负";
    return false;
  }
  return true;
}

bool read_optional_int(const sol::table &table, const char *key,
                       std::optional<int> &out, std::string &error,
                       const std::string &prefix) {
  const sol::object value = table[key];
  if (is_nil(value)) {
    return true;
  }
  std::int64_t raw = 0;
  if (!read_int(value, raw) || raw < -2147483648LL || raw > 2147483647LL) {
    error = prefix + key + " 必须是整数";
    return false;
  }
  out = static_cast<int>(raw);
  return true;
}

bool read_required_string(const sol::table &table, const char *key,
                          std::string &out, std::string &error,
                          const std::string &prefix, bool non_empty) {
  if (!read_string(table[key], out)) {
    error = prefix + key + " 必须是字符串";
    return false;
  }
  if (non_empty && out.empty()) {
    error = prefix + key + " 不能为空";
    return false;
  }
  return true;
}

bool read_ref(const sol::object &value, EntityType type,
              const std::string &library_id, SourceRef &out,
              std::string &error) {
  if (value.get_type() == sol::type::string) {
    out.entity_id = value.as<std::string>();
  } else if (value.get_type() == sol::type::table) {
    const sol::table table = value.as<sol::table>();
    if (!read_string(table["entity_id"], out.entity_id)) {
      error = "ref 必须是 entity_id 字符串或含 entity_id 的表";
      return false;
    }
    const sol::object entity_type = table["entity_type"];
    if (!is_nil(entity_type)) {
      std::string text;
      if (!read_string(entity_type, text) ||
          media_library::parse_entity_type(text) !=
              std::optional<EntityType>(type)) {
        error = "ref.entity_type 与调用上下文不一致";
        return false;
      }
    }
  } else {
    error = "ref 必须是 entity_id 字符串或含 entity_id 的表";
    return false;
  }
  if (out.entity_id.empty()) {
    error = "ref.entity_id 不能为空";
    return false;
  }
  out.library_id = library_id;
  out.entity_type = type;
  return true;
}

bool read_ref_array(const sol::object &value, EntityType type,
                    const std::string &library_id,
                    std::vector<SourceRef> &out, std::string &error) {
  if (value.get_type() != sol::type::table) {
    error = "参数必须是 ref 数组";
    return false;
  }
  const sol::table array = value.as<sol::table>();
  const std::size_t size = array.size();
  out.reserve(size);
  for (std::size_t i = 1; i <= size; ++i) {
    SourceRef ref;
    if (!read_ref(array[i], type, library_id, ref, error)) {
      error = "第 " + std::to_string(i) + " 项：" + error;
      return false;
    }
    out.push_back(std::move(ref));
  }
  return true;
}

// ---------------------------------------------------------------------------
// 输入解析

bool read_track_create(const sol::table &table, const std::string &library_id,
                       TrackCreate &out, std::string &error) {
  const std::string prefix = "track.";
  if (!read_required_string(table, "storage_entity_id", out.storage_entity_id,
                            error, prefix, true)) {
    return false;
  }
  if (!read_required_string(table, "title", out.title, error, prefix, true)) {
    return false;
  }
  if (!read_required_int(table, "duration_ms", out.duration_ms, error,
                         prefix)) {
    return false;
  }
  std::int64_t bitrate = 0;
  if (!read_required_int(table, "bitrate", bitrate, error, prefix)) {
    return false;
  }
  if (bitrate > 2147483647LL) {
    error = "track.bitrate 超出范围";
    return false;
  }
  out.bitrate = static_cast<int>(bitrate);
  std::int64_t sample_rate = 0;
  if (!read_required_int(table, "sample_rate", sample_rate, error, prefix)) {
    return false;
  }
  if (sample_rate > 2147483647LL) {
    error = "track.sample_rate 超出范围";
    return false;
  }
  out.sample_rate = static_cast<int>(sample_rate);
  std::int64_t channels = 0;
  if (!read_required_int(table, "channels", channels, error, prefix)) {
    return false;
  }
  if (channels > 2147483647LL) {
    error = "track.channels 超出范围";
    return false;
  }
  out.channels = static_cast<int>(channels);
  if (!read_required_int(table, "size_bytes", out.size_bytes, error, prefix)) {
    return false;
  }
  if (!read_required_string(table, "format", out.format, error, prefix, true)) {
    return false;
  }
  if (!read_optional_int(table, "track_no", out.track_no, error, prefix) ||
      !read_optional_int(table, "disc_no", out.disc_no, error, prefix)) {
    return false;
  }
  const sol::object artists = table["artists"];
  if (!is_nil(artists) &&
      !read_ref_array(artists, EntityType::Artist, library_id, out.artists,
                      error)) {
    error = "track.artists：" + error;
    return false;
  }
  const sol::object album = table["album"];
  if (!is_nil(album)) {
    SourceRef ref;
    if (!read_ref(album, EntityType::Album, library_id, ref, error)) {
      error = "track.album：" + error;
      return false;
    }
    out.album = std::move(ref);
  }
  return true;
}

bool read_album_create(const sol::table &table, const std::string &library_id,
                       AlbumCreate &out, std::string &error) {
  const std::string prefix = "album.";
  if (!read_required_string(table, "title", out.title, error, prefix, true)) {
    return false;
  }
  if (!read_optional_int(table, "year", out.year, error, prefix)) {
    return false;
  }
  const sol::object artists = table["album_artists"];
  if (!is_nil(artists)) {
    std::vector<SourceRef> refs;
    if (!read_ref_array(artists, EntityType::Artist, library_id, refs, error)) {
      error = "album.album_artists：" + error;
      return false;
    }
    out.album_artists.reserve(refs.size());
    for (const auto &ref : refs) {
      out.album_artists.push_back(media_library::as_album_artist_ref(ref));
    }
  }
  const sol::object artwork = table["artwork_storage_entity_id"];
  if (!is_nil(artwork)) {
    std::string text;
    if (!read_string(artwork, text) || text.empty()) {
      error = "album.artwork_storage_entity_id 必须是非空字符串";
      return false;
    }
    out.artwork_storage_entity_id = std::move(text);
  }
  return true;
}

bool read_artist_create(const sol::table &table, ArtistCreate &out,
                        std::string &error) {
  if (!read_required_string(table, "name", out.name, error, "artist.", true)) {
    return false;
  }
  const sol::object sort_name = table["sort_name"];
  if (!is_nil(sort_name)) {
    std::string text;
    if (!read_string(sort_name, text)) {
      error = "artist.sort_name 必须是字符串";
      return false;
    }
    out.sort_name = std::move(text);
  }
  return true;
}

bool read_patch_value(const sol::object &value, const std::string &key,
                      std::string &error, std::string &out) {
  if (!read_string(value, out)) {
    error = key + " 必须是字符串";
    return false;
  }
  return true;
}

bool read_track_update(const sol::table &table, const std::string &library_id,
                       TrackUpdate &out, std::string &error) {
  if (!read_ref(table, EntityType::Track, library_id, out.ref, error)) {
    return false;
  }
  const sol::object title = table["title"];
  if (!is_nil(title)) {
    std::string text;
    if (!read_patch_value(title, "title", error, text)) {
      return false;
    }
    out.patch.title = Patch<std::string>::set(std::move(text));
  }
  for (const auto &[key, target] :
       {std::pair{"track_no", &out.patch.track_no},
        std::pair{"disc_no", &out.patch.disc_no}}) {
    const sol::object value = table[key];
    if (is_nil(value)) {
      continue;
    }
    if (is_false(value)) {
      *target = Patch<int>::clear();
      continue;
    }
    std::int64_t raw = 0;
    if (!read_int(value, raw) || raw < 0 || raw > 2147483647LL) {
      error = std::string(key) + " 必须是整数或 false";
      return false;
    }
    *target = Patch<int>::set(static_cast<int>(raw));
  }
  const sol::object artists = table["artists"];
  if (!is_nil(artists)) {
    std::vector<SourceRef> refs;
    if (is_false(artists)) {
      out.patch.artists = Patch<std::vector<ArtistRef>>::clear();
    } else {
      if (!read_ref_array(artists, EntityType::Artist, library_id, refs,
                          error)) {
        error = "artists：" + error;
        return false;
      }
      if (refs.empty()) {
        out.patch.artists = Patch<std::vector<ArtistRef>>::clear();
      } else {
        out.patch.artists = Patch<std::vector<ArtistRef>>::set(std::move(refs));
      }
    }
  }
  const sol::object album = table["album"];
  if (!is_nil(album)) {
    if (is_false(album)) {
      out.patch.album = Patch<AlbumRef>::clear();
    } else {
      SourceRef ref;
      if (!read_ref(album, EntityType::Album, library_id, ref, error)) {
        error = "album：" + error;
        return false;
      }
      out.patch.album = Patch<AlbumRef>::set(std::move(ref));
    }
  }
  return true;
}

bool read_album_update(const sol::table &table, const std::string &library_id,
                       AlbumUpdate &out, std::string &error) {
  if (!read_ref(table, EntityType::Album, library_id, out.ref, error)) {
    return false;
  }
  const sol::object title = table["title"];
  if (!is_nil(title)) {
    std::string text;
    if (!read_patch_value(title, "title", error, text)) {
      return false;
    }
    out.patch.title = Patch<std::string>::set(std::move(text));
  }
  const sol::object year = table["year"];
  if (!is_nil(year)) {
    if (is_false(year)) {
      out.patch.year = Patch<int>::clear();
    } else {
      std::int64_t raw = 0;
      if (!read_int(year, raw) || raw < 0 || raw > 2147483647LL) {
        error = "year 必须是整数或 false";
        return false;
      }
      out.patch.year = Patch<int>::set(static_cast<int>(raw));
    }
  }
  const sol::object artists = table["album_artists"];
  if (!is_nil(artists)) {
    std::vector<SourceRef> refs;
    if (is_false(artists)) {
      out.patch.album_artists = Patch<std::vector<AlbumArtistRef>>::clear();
    } else {
      if (!read_ref_array(artists, EntityType::Artist, library_id, refs,
                          error)) {
        error = "album_artists：" + error;
        return false;
      }
      std::vector<AlbumArtistRef> converted;
      converted.reserve(refs.size());
      for (const auto &ref : refs) {
        converted.push_back(media_library::as_album_artist_ref(ref));
      }
      if (converted.empty()) {
        out.patch.album_artists = Patch<std::vector<AlbumArtistRef>>::clear();
      } else {
        out.patch.album_artists =
            Patch<std::vector<AlbumArtistRef>>::set(std::move(converted));
      }
    }
  }
  const sol::object artwork = table["artwork_storage_entity_id"];
  if (!is_nil(artwork)) {
    if (is_false(artwork)) {
      out.patch.artwork_storage_entity_id = Patch<std::string>::clear();
    } else {
      std::string text;
      if (!read_string(artwork, text) || text.empty()) {
        error = "artwork_storage_entity_id 必须是非空字符串或 false";
        return false;
      }
      out.patch.artwork_storage_entity_id =
          Patch<std::string>::set(std::move(text));
    }
  }
  return true;
}

bool read_artist_update(const sol::table &table, const std::string &library_id,
                        ArtistUpdate &out, std::string &error) {
  if (!read_ref(table, EntityType::Artist, library_id, out.ref, error)) {
    return false;
  }
  const sol::object name = table["name"];
  if (!is_nil(name)) {
    std::string text;
    if (!read_patch_value(name, "name", error, text)) {
      return false;
    }
    out.patch.name = Patch<std::string>::set(std::move(text));
  }
  const sol::object sort_name = table["sort_name"];
  if (!is_nil(sort_name)) {
    if (is_false(sort_name)) {
      out.patch.sort_name = Patch<std::string>::clear();
    } else {
      std::string text;
      if (!read_string(sort_name, text)) {
        error = "sort_name 必须是字符串或 false";
        return false;
      }
      out.patch.sort_name = Patch<std::string>::set(std::move(text));
    }
  }
  return true;
}

bool read_search_query(const sol::table &table, media_library::SearchQuery &out,
                       std::string &error) {
  if (!read_string(table["text"], out.text)) {
    error = "search.text 必须是字符串";
    return false;
  }
  const sol::object library_id = table["library_id"];
  if (!is_nil(library_id)) {
    error = "search 不接受 library_id，由句柄决定";
    return false;
  }
  const sol::object types = table["types"];
  if (!is_nil(types)) {
    if (types.get_type() != sol::type::table) {
      error = "search.types 必须是字符串数组";
      return false;
    }
    const sol::table array = types.as<sol::table>();
    for (std::size_t i = 1; i <= array.size(); ++i) {
      std::string text;
      if (!read_string(array[i], text)) {
        error = "search.types 必须是字符串数组";
        return false;
      }
      const auto type = media_library::parse_entity_type(text);
      if (!type.has_value()) {
        error = "search.types 含未知类型 '" + text + "'";
        return false;
      }
      out.types.push_back(*type);
    }
  }
  for (const auto &[key, target] :
       {std::pair{"artists", &out.artists},
        std::pair{"album_artists", &out.album_artists}}) {
    const sol::object value = table[key];
    if (is_nil(value)) {
      continue;
    }
    if (value.get_type() != sol::type::table) {
      error = std::string("search.") + key + " 必须是字符串数组";
      return false;
    }
    const sol::table array = value.as<sol::table>();
    for (std::size_t i = 1; i <= array.size(); ++i) {
      std::string text;
      if (!read_string(array[i], text)) {
        error = std::string("search.") + key + " 必须是字符串数组";
        return false;
      }
      target->push_back(std::move(text));
    }
  }
  const sol::object limit = table["limit"];
  if (!is_nil(limit)) {
    std::int64_t raw = 0;
    if (!read_int(limit, raw) || raw <= 0 || raw > 200) {
      error = "search.limit 必须是 1..200 的整数";
      return false;
    }
    out.page.limit = static_cast<int>(raw);
  }
  const sol::object offset = table["offset"];
  if (!is_nil(offset)) {
    std::int64_t raw = 0;
    if (!read_int(offset, raw) || raw < 0) {
      error = "search.offset 必须是非负整数";
      return false;
    }
    out.page.offset = static_cast<int>(raw);
  }
  const sol::object cursor = table["cursor"];
  if (!is_nil(cursor)) {
    std::string text;
    if (!read_string(cursor, text)) {
      error = "search.cursor 必须是字符串";
      return false;
    }
    out.page.cursor = std::move(text);
  }
  const sol::object locale = table["locale"];
  if (!is_nil(locale)) {
    std::string text;
    if (!read_string(locale, text)) {
      error = "search.locale 必须是字符串";
      return false;
    }
    out.locale = std::move(text);
  }
  const sol::object unplayable = table["include_unplayable"];
  if (!is_nil(unplayable)) {
    if (unplayable.get_type() != sol::type::boolean) {
      error = "search.include_unplayable 必须是布尔值";
      return false;
    }
    out.include_unplayable = unplayable.as<bool>();
  }
  return true;
}

// ---------------------------------------------------------------------------
// 输出编码

sol::table push_ref(sol::state_view view, const SourceRef &ref) {
  sol::table table = view.create_table(0, 3);
  table["library_id"] = ref.library_id;
  table["entity_type"] =
      std::string(media_library::entity_type_name(ref.entity_type));
  table["entity_id"] = ref.entity_id;
  return table;
}

template <typename Link>
sol::table push_links(sol::state_view view, const std::vector<Link> &links) {
  sol::table array = view.create_table(static_cast<int>(links.size()), 0);
  int index = 1;
  for (const auto &link : links) {
    sol::table item = view.create_table(0, 2);
    item["ref"] = push_ref(view, link.ref);
    item["name"] = link.name;
    array[index++] = item;
  }
  return array;
}

sol::table push_artist_links(sol::state_view view,
                             const std::vector<ArtistLink> &links) {
  return push_links(view, links);
}

sol::table push_album_artist_links(
    sol::state_view view,
    const std::vector<media_library::AlbumArtistLink> &links) {
  return push_links(view, links);
}

sol::table push_track(sol::state_view view, const Track &track) {
  sol::table table = view.create_table(0, 20);
  table["ref"] = push_ref(view, track.ref);
  table["title"] = track.title;
  table["artists"] = push_artist_links(view, track.artists);
  table["album_artists"] = push_album_artist_links(view, track.album_artists);
  if (track.album.has_value()) {
    sol::table album = view.create_table(0, 2);
    album["ref"] = push_ref(view, track.album->ref);
    album["title"] = track.album->title;
    table["album"] = album;
  }
  if (track.track_no.has_value()) {
    table["track_no"] = *track.track_no;
  }
  if (track.disc_no.has_value()) {
    table["disc_no"] = *track.disc_no;
  }
  if (track.year.has_value()) {
    table["year"] = *track.year;
  }
  if (track.duration_ms.has_value()) {
    table["duration_ms"] = *track.duration_ms;
  }
  if (track.audio.bitrate_kbps.has_value()) {
    table["bitrate"] = *track.audio.bitrate_kbps;
  }
  if (track.audio.sample_rate.has_value()) {
    table["sample_rate"] = *track.audio.sample_rate;
  }
  if (track.audio.channels.has_value()) {
    table["channels"] = *track.audio.channels;
  }
  table["format"] = track.audio.format;
  if (track.audio.size_bytes.has_value()) {
    table["size_bytes"] = *track.audio.size_bytes;
  }
  sol::table genres = view.create_table(static_cast<int>(track.genres.size()), 0);
  int genre_index = 1;
  for (const auto &genre : track.genres) {
    genres[genre_index++] = genre;
  }
  table["genres"] = genres;
  table["playable"] = track.playable;
  if (track.date.has_value()) {
    table["date"] = *track.date;
  }
  return table;
}

sol::table push_album(sol::state_view view, const Album &album) {
  sol::table table = view.create_table(0, 6);
  table["ref"] = push_ref(view, album.ref);
  table["title"] = album.title;
  table["artists"] = push_album_artist_links(view, album.artists);
  if (album.year.has_value()) {
    table["year"] = *album.year;
  }
  if (album.date.has_value()) {
    table["date"] = *album.date;
  }
  sol::table genres = view.create_table(static_cast<int>(album.genres.size()), 0);
  int index = 1;
  for (const auto &genre : album.genres) {
    genres[index++] = genre;
  }
  table["genres"] = genres;
  return table;
}

sol::table push_artist(sol::state_view view, const Artist &artist) {
  sol::table table = view.create_table(0, 3);
  table["ref"] = push_ref(view, artist.ref);
  table["name"] = artist.name;
  table["sort_name"] = artist.sort_name;
  return table;
}

sol::table push_hit(sol::state_view view,
                    const media_library::SearchHit &hit) {
  sol::table table = view.create_table(0, 12);
  table["kind"] = std::string(media_library::entity_type_name(hit.kind));
  table["ref"] = push_ref(view, hit.ref);
  table["title"] = hit.title;
  if (hit.subtitle.has_value()) {
    table["subtitle"] = *hit.subtitle;
  }
  table["artists"] = push_artist_links(view, hit.artists);
  table["album_artists"] = push_album_artist_links(view, hit.album_artists);
  if (hit.album.has_value()) {
    sol::table album = view.create_table(0, 2);
    album["ref"] = push_ref(view, hit.album->ref);
    album["title"] = hit.album->title;
    table["album"] = album;
  }
  if (hit.duration_ms.has_value()) {
    table["duration_ms"] = *hit.duration_ms;
  }
  table["playable"] = hit.playable;
  return table;
}

template <typename T, typename PushFn>
Encoder encode_array(std::vector<T> values, PushFn push) {
  auto shared = std::make_shared<std::vector<T>>(std::move(values));
  return [shared, push](sol::state_view view) {
    sol::table array = view.create_table(static_cast<int>(shared->size()), 0);
    int index = 1;
    for (const auto &value : *shared) {
      array[index++] = push(view, value);
    }
    push_value(view, array);
  };
}

Encoder encode_tracks(std::vector<Track> tracks) {
  return encode_array<Track>(std::move(tracks),
                             [](sol::state_view view, const Track &track) {
                               return push_track(view, track);
                             });
}

Encoder encode_albums(std::vector<Album> albums) {
  return encode_array<Album>(std::move(albums),
                             [](sol::state_view view, const Album &album) {
                               return push_album(view, album);
                             });
}

Encoder encode_artists(std::vector<Artist> artists) {
  return encode_array<Artist>(std::move(artists),
                              [](sol::state_view view, const Artist &artist) {
                                return push_artist(view, artist);
                              });
}

Encoder encode_page(media_library::Page<media_library::SearchHit> page) {
  auto shared = std::make_shared<media_library::Page<media_library::SearchHit>>(
      std::move(page));
  return [shared](sol::state_view view) {
    sol::table table = view.create_table(0, 3);
    sol::table items =
        view.create_table(static_cast<int>(shared->items.size()), 0);
    int index = 1;
    for (const auto &hit : shared->items) {
      items[index++] = push_hit(view, hit);
    }
    table["items"] = items;
    if (shared->next_cursor.has_value()) {
      table["next_cursor"] = *shared->next_cursor;
    }
    table["has_more"] = shared->has_more;
    push_value(view, table);
  };
}

Encoder encode_ok() {
  return [](sol::state_view view) {
    sol::stack::push(view.lua_state(), true);
  };
}

// ---------------------------------------------------------------------------
// awaitable

class PendingCall final : public PluginAwaitable {
public:
  PendingCall(std::shared_ptr<PluginExecutor> executor,
              std::function<void()> on_finish)
      : executor_(std::move(executor)), on_finish_(std::move(on_finish)) {}

  const std::shared_ptr<PluginExecutor> &executor() const { return executor_; }
  std::shared_ptr<RequestCancel> token() const { return cancel_token_; }
  bool is_cancelled() const {
    return cancelled_.load(std::memory_order_relaxed) ||
           cancel_token_->stopped();
  }

  bool ready() const noexcept override {
    return ready_.load(std::memory_order_acquire);
  }

  bool mark_awaiting() {
    bool expected = false;
    return awaiting_.compare_exchange_strong(expected, true);
  }
  void clear_awaiting() { awaiting_.store(false, std::memory_order_relaxed); }

  void succeed(Encoder encoder) {
    try {
      complete(true, std::move(encoder), Error{});
    } catch (...) {
    }
  }

  void fail(Error error) {
    try {
      complete(false, nullptr, std::move(error));
    } catch (...) {
    }
  }

  void fail(ErrorCode code, std::string message, bool retryable = false) {
    Error error = Error::make(code, std::move(message));
    error.retryable = retryable;
    fail(std::move(error));
  }

  void cancel() noexcept override {
    bool notify = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (taken_) {
        return;
      }
      cancelled_.store(true, std::memory_order_relaxed);
      cancel_token_->cancel(StopReason::ClientGone);
      if (!resolved_) {
        resolved_ = true;
        error_ = cancelled_error();
        ready_.store(true, std::memory_order_release);
        if (!on_finish_called_) {
          on_finish_called_ = true;
          notify = true;
        }
      }
    }
    if (notify) {
      if (on_finish_) {
        on_finish_();
      }
      wake();
    }
  }

  int push_results(sol::state_view view) override {
    Encoder encoder;
    std::optional<Error> error;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      awaiting_.store(false, std::memory_order_relaxed);
      if (!resolved_) {
        return reject_code(view.lua_state(), ErrorCode::Internal,
                           "库操作尚未完成");
      }
      if (taken_) {
        return reject_code(view.lua_state(), ErrorCode::InvalidRequest,
                           "结果已被取走");
      }
      taken_ = true;
      encoder = encoder_;
      error = error_;
    }
    if (error.has_value()) {
      return push_error(view.lua_state(), *error);
    }
    if (!encoder) {
      return reject_code(view.lua_state(), ErrorCode::Internal,
                         "库操作没有返回结果");
    }
    try {
      encoder(view);
    } catch (const std::exception &ex) {
      return reject_code(view.lua_state(), ErrorCode::Internal,
                         std::string("无法转换库操作结果：") + ex.what());
    } catch (...) {
      return reject_code(view.lua_state(), ErrorCode::Internal,
                         "无法转换库操作结果");
    }
    push_nil(view);
    return 2;
  }

private:
  void complete(bool ok, Encoder encoder, Error error) {
    bool notify = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (resolved_) {
        return;
      }
      resolved_ = true;
      if (ok) {
        encoder_ = std::move(encoder);
      } else {
        error_ = std::move(error);
      }
      ready_.store(true, std::memory_order_release);
      if (!on_finish_called_) {
        on_finish_called_ = true;
        notify = true;
      }
    }
    if (notify) {
      if (on_finish_) {
        on_finish_();
      }
      wake();
    }
  }

  void wake() noexcept {
    try {
      if (executor_) {
        executor_->post([] {});
      }
    } catch (...) {
    }
  }

  std::shared_ptr<PluginExecutor> executor_;
  std::function<void()> on_finish_;
  std::shared_ptr<RequestCancel> cancel_token_ =
      std::make_shared<RequestCancel>();
  std::mutex mutex_;
  std::atomic<bool> ready_{false};
  std::atomic<bool> awaiting_{false};
  std::atomic<bool> cancelled_{false};
  bool resolved_ = false;
  bool taken_ = false;
  bool on_finish_called_ = false;
  Encoder encoder_;
  std::optional<Error> error_;
};

// ---------------------------------------------------------------------------
// 模块状态

struct PluginState;

struct HandleState {
  std::shared_ptr<Library> library;
  std::string library_id;
  std::string display_name;
  std::string platform;
  std::vector<CapabilityId> granted;
  std::weak_ptr<Impl> impl;
  std::weak_ptr<PluginState> state;
  std::mutex mutex;
  bool closed = false;
};

using HandlePtr = std::shared_ptr<HandleState>;

struct PluginState {
  std::string plugin_id;
  std::shared_ptr<PluginExecutor> executor;
  std::mutex mutex;
  bool closed = false;
  std::size_t inflight = 0;
  std::size_t max_pending = 16;
  std::vector<std::weak_ptr<PendingCall>> pendings;
};

// 嵌套 Impl 的定义与成员定义都在 namespace 作用域，见文件头别名。
} // namespace

struct LibraryRegistryModule::Impl : std::enable_shared_from_this<Impl> {
  Impl(std::shared_ptr<LibraryRegistry> registry,
       LibraryRegistryModule::Options options);
  ~Impl() { stop(); }

  std::shared_ptr<LibraryRegistry> registry_;
  Options options_;
  std::shared_ptr<ITaskPool> pool_;
  std::mutex states_mutex_;
  std::map<std::string, std::shared_ptr<PluginState>> states_;
  std::atomic<bool> closed_{false};

  using WriterWork =
      std::function<Result<Encoder>(LibraryWriter &, const CallContext &)>;
  using SearchWork =
      std::function<Result<Encoder>(Searcher &, const CallContext &)>;

  Status install(const PluginModuleContext &ctx);
  void cancel_state(PluginState &state);
  void stop() noexcept;

  std::shared_ptr<PendingCall>
  submit_work(const HandlePtr &handle,
              std::function<void(const CallContext &, PendingCall &)> work);
  std::shared_ptr<PendingCall> start_writer(const HandlePtr &handle,
                                            CapabilityId capability,
                                            WriterWork work);
  std::shared_ptr<PendingCall> start_search(const HandlePtr &handle,
                                            SearchWork work);
  void run_writer(const HandlePtr &handle, CapabilityId capability,
                  const CallContext &ctx, PendingCall &pending,
                  const WriterWork &work);
  void run_search(const HandlePtr &handle, const CallContext &ctx,
                  PendingCall &pending, const SearchWork &work);
};

namespace {

// ---------------------------------------------------------------------------
// Lua 绑定

PendingPtr *pending_slot(lua_State *L, int index) {
  return static_cast<PendingPtr *>(luaL_testudata(L, index, kCallMeta));
}

HandlePtr *handle_slot(lua_State *L, int index) {
  return static_cast<HandlePtr *>(luaL_testudata(L, index, kHandleMeta));
}

void push_pending(lua_State *L, PendingPtr pending) {
  auto *slot =
      static_cast<PendingPtr *>(lua_newuserdatauv(L, sizeof(PendingPtr), 0));
  new (slot) PendingPtr(std::move(pending));
  luaL_getmetatable(L, kCallMeta);
  lua_setmetatable(L, -2);
}

void push_handle(lua_State *L, HandlePtr handle) {
  auto *slot = static_cast<HandlePtr *>(lua_newuserdatauv(L, sizeof(HandlePtr), 0));
  new (slot) HandlePtr(std::move(handle));
  luaL_getmetatable(L, kHandleMeta);
  lua_setmetatable(L, -2);
}

struct ModuleContext {
  std::weak_ptr<Impl> impl;
  std::weak_ptr<PluginState> state;
};
using ContextPtr = std::shared_ptr<ModuleContext>;

void push_context(lua_State *L, ContextPtr context) {
  auto *slot =
      static_cast<ContextPtr *>(lua_newuserdatauv(L, sizeof(ContextPtr), 0));
  new (slot) ContextPtr(std::move(context));
  luaL_getmetatable(L, kContextMeta);
  lua_setmetatable(L, -2);
}

ContextPtr context_from_upvalue(lua_State *L) {
  auto *slot = static_cast<ContextPtr *>(
      luaL_testudata(L, lua_upvalueindex(1), kContextMeta));
  return slot ? *slot : nullptr;
}

int lua_pending_await(lua_State *L) {
  auto *slot = pending_slot(L, 1);
  if (slot == nullptr || !*slot) {
    return reject_code(L, ErrorCode::Internal, "无效的库操作句柄");
  }
  const PendingPtr pending = *slot;
  if (!pending->mark_awaiting()) {
    return reject_code(L, ErrorCode::InvalidRequest, "该请求已在等待中");
  }
  int count = 0;
  try {
    if (pending->executor()) {
      count = pending->executor()->await(pending);
    }
    if (count == 0 && pending->ready()) {
      sol::state_view view(L);
      count = pending->push_results(view);
    }
  } catch (...) {
    pending->clear_awaiting();
    return reject_code(L, ErrorCode::Internal, "无法等待库操作结果");
  }
  pending->clear_awaiting();
  if (count == 0) {
    return reject_code(L, ErrorCode::Internal, "无法等待库操作结果");
  }
  return count;
}

int lua_pending_cancel(lua_State *L) {
  auto *slot = pending_slot(L, 1);
  if (slot == nullptr || !*slot) {
    return reject_code(L, ErrorCode::Internal, "无效的库操作句柄");
  }
  (*slot)->cancel();
  return 0;
}

int lua_pending_gc(lua_State *L) {
  auto *slot = pending_slot(L, 1);
  if (slot == nullptr) {
    return 0;
  }
  try {
    (*slot)->cancel();
  } catch (...) {
  }
  std::destroy_at(slot);
  return 0;
}

int lua_handle_close(lua_State *L) {
  auto *slot = handle_slot(L, 1);
  if (slot == nullptr || !*slot) {
    return reject_code(L, ErrorCode::Internal, "无效的库句柄");
  }
  {
    std::lock_guard<std::mutex> lock((*slot)->mutex);
    (*slot)->closed = true;
  }
  lua_pushboolean(L, 1);
  return 1;
}

int lua_handle_gc(lua_State *L) {
  auto *slot = handle_slot(L, 1);
  if (slot != nullptr) {
    std::destroy_at(slot);
  }
  return 0;
}

bool handle_grants(const HandlePtr &handle, CapabilityId capability) {
  return std::find(handle->granted.begin(), handle->granted.end(), capability) !=
         handle->granted.end();
}

int lua_create_tracks(lua_State *L);
int lua_update_tracks(lua_State *L);
int lua_delete_tracks(lua_State *L);
int lua_create_albums(lua_State *L);
int lua_update_albums(lua_State *L);
int lua_delete_albums(lua_State *L);
int lua_create_artists(lua_State *L);
int lua_update_artists(lua_State *L);
int lua_delete_artists(lua_State *L);
int lua_set_track_lyrics(lua_State *L);
int lua_search(lua_State *L);

int lua_handle_index(lua_State *L) {
  auto *slot = handle_slot(L, 1);
  if (slot == nullptr || !*slot) {
    lua_pushnil(L);
    return 1;
  }
  const HandlePtr &handle = *slot;
  if (lua_type(L, 2) != LUA_TSTRING) {
    lua_pushnil(L);
    return 1;
  }
  const std::string key = lua_tostring(L, 2);
  if (key == "id") {
    lua_pushlstring(L, handle->library_id.data(), handle->library_id.size());
    return 1;
  }
  if (key == "name") {
    lua_pushlstring(L, handle->display_name.data(), handle->display_name.size());
    return 1;
  }
  if (key == "platform") {
    lua_pushlstring(L, handle->platform.data(), handle->platform.size());
    return 1;
  }
  if (key == "capabilities") {
    sol::state_view view(L);
    sol::table array =
        view.create_table(static_cast<int>(handle->granted.size()), 0);
    int index = 1;
    for (const auto capability : handle->granted) {
      array[index++] = capability_wire(capability);
    }
    push_value(view, array);
    return 1;
  }
  if (key == "close") {
    lua_pushcfunction(L, lua_handle_close);
    return 1;
  }

  struct Entry {
    const char *name;
    CapabilityId capability;
    lua_CFunction function;
  };
  static const Entry entries[] = {
      {"create_tracks", CapabilityId::LibraryWrite, lua_create_tracks},
      {"update_tracks", CapabilityId::LibraryWrite, lua_update_tracks},
      {"delete_tracks", CapabilityId::LibraryWrite, lua_delete_tracks},
      {"create_albums", CapabilityId::LibraryWrite, lua_create_albums},
      {"update_albums", CapabilityId::LibraryWrite, lua_update_albums},
      {"delete_albums", CapabilityId::LibraryWrite, lua_delete_albums},
      {"create_artists", CapabilityId::LibraryWrite, lua_create_artists},
      {"update_artists", CapabilityId::LibraryWrite, lua_update_artists},
      {"delete_artists", CapabilityId::LibraryWrite, lua_delete_artists},
      {"set_track_lyrics", CapabilityId::LibraryWrite, lua_set_track_lyrics},
      {"search", CapabilityId::Search, lua_search},
  };
  for (const auto &entry : entries) {
    if (key != entry.name) {
      continue;
    }
    if (!handle_grants(handle, entry.capability)) {
      lua_pushnil(L);
      return 1;
    }
    lua_pushcfunction(L, entry.function);
    return 1;
  }
  lua_pushnil(L);
  return 1;
}

void ensure_metatables(lua_State *L) {
  if (luaL_newmetatable(L, kCallMeta)) {
    lua_pushcfunction(L, lua_pending_await);
    lua_setfield(L, -2, "await");
    lua_pushcfunction(L, lua_pending_cancel);
    lua_setfield(L, -2, "cancel");
    lua_pushvalue(L, -1);
    lua_setfield(L, -2, "__index");
    lua_pushcfunction(L, lua_pending_gc);
    lua_setfield(L, -2, "__gc");
    lua_pushstring(L, kCallMeta);
    lua_setfield(L, -2, "__metatable");
  }
  lua_pop(L, 1);

  if (luaL_newmetatable(L, kHandleMeta)) {
    lua_pushcfunction(L, lua_handle_close);
    lua_setfield(L, -2, "close");
    lua_pushcfunction(L, lua_handle_index);
    lua_setfield(L, -2, "__index");
    lua_pushcfunction(L, lua_handle_gc);
    lua_setfield(L, -2, "__gc");
    lua_pushstring(L, kHandleMeta);
    lua_setfield(L, -2, "__metatable");
  }
  lua_pop(L, 1);

  if (luaL_newmetatable(L, kContextMeta)) {
    lua_pushcfunction(L, [](lua_State *state) -> int {
      auto *slot = static_cast<ContextPtr *>(
          luaL_testudata(state, 1, kContextMeta));
      if (slot != nullptr) {
        std::destroy_at(slot);
      }
      return 0;
    });
    lua_setfield(L, -2, "__gc");
    lua_pushstring(L, kContextMeta);
    lua_setfield(L, -2, "__metatable");
  }
  lua_pop(L, 1);
}

int check_handle(lua_State *L, HandlePtr &handle, std::shared_ptr<Impl> &impl) {
  auto *slot = handle_slot(L, 1);
  if (slot == nullptr || !*slot) {
    return reject_code(L, ErrorCode::Internal, "无效的库句柄");
  }
  handle = *slot;
  {
    std::lock_guard<std::mutex> lock(handle->mutex);
    if (handle->closed) {
      return reject_code(L, ErrorCode::Cancelled, "库句柄已关闭");
    }
  }
  impl = handle->impl.lock();
  if (!impl) {
    return reject_code(L, ErrorCode::Cancelled, "库模块已停止");
  }
  return 0;
}

bool read_table_arg(lua_State *L, int index, sol::table &out) {
  if (lua_gettop(L) < index || lua_type(L, index) != LUA_TTABLE) {
    return false;
  }
  out = sol::stack::get<sol::table>(L, index);
  return true;
}

template <typename T, typename Reader>
bool read_input_array(const sol::table &array, Reader reader,
                      std::vector<T> &out, std::string &error) {
  const std::size_t size = array.size();
  out.reserve(size);
  for (std::size_t i = 1; i <= size; ++i) {
    const sol::object item = array[i];
    if (item.get_type() != sol::type::table) {
      error = "第 " + std::to_string(i) + " 项必须是表";
      return false;
    }
    T value{};
    if (!reader(item.as<sol::table>(), value, error)) {
      error = "第 " + std::to_string(i) + " 项：" + error;
      return false;
    }
    out.push_back(std::move(value));
  }
  return true;
}

int lua_create_tracks(lua_State *L) {
  HandlePtr handle;
  std::shared_ptr<Impl> impl;
  if (const int rc = check_handle(L, handle, impl)) {
    return rc;
  }
  sol::table array;
  if (!read_table_arg(L, 2, array)) {
    return reject_code(L, ErrorCode::InvalidRequest,
                       "create_tracks 需要曲目数组");
  }
  std::string error;
  std::vector<TrackCreate> inputs;
  const std::string library_id = handle->library_id;
  if (!read_input_array<TrackCreate>(
          array,
          [&library_id](const sol::table &item, TrackCreate &value,
                        std::string &out) {
            return read_track_create(item, library_id, value, out);
          },
          inputs, error)) {
    return reject_code(L, ErrorCode::InvalidRequest, error);
  }
  auto shared = std::make_shared<std::vector<TrackCreate>>(std::move(inputs));
  auto pending = impl->start_writer(
      handle, CapabilityId::LibraryWrite,
      [shared](LibraryWriter &writer, const CallContext &ctx)
          -> Result<Encoder> {
        auto result = writer.create_tracks(*shared, ctx);
        if (!result.ok()) {
          return Result<Encoder>::failure(result.error());
        }
        return Result<Encoder>::success(encode_tracks(std::move(result.value())));
      });
  push_pending(L, std::move(pending));
  return 1;
}

int lua_update_tracks(lua_State *L) {
  HandlePtr handle;
  std::shared_ptr<Impl> impl;
  if (const int rc = check_handle(L, handle, impl)) {
    return rc;
  }
  sol::table array;
  if (!read_table_arg(L, 2, array)) {
    return reject_code(L, ErrorCode::InvalidRequest,
                       "update_tracks 需要更新数组");
  }
  std::string error;
  std::vector<TrackUpdate> inputs;
  const std::string library_id = handle->library_id;
  if (!read_input_array<TrackUpdate>(
          array,
          [&library_id](const sol::table &item, TrackUpdate &value,
                        std::string &out) {
            return read_track_update(item, library_id, value, out);
          },
          inputs, error)) {
    return reject_code(L, ErrorCode::InvalidRequest, error);
  }
  auto shared = std::make_shared<std::vector<TrackUpdate>>(std::move(inputs));
  auto pending = impl->start_writer(
      handle, CapabilityId::LibraryWrite,
      [shared](LibraryWriter &writer, const CallContext &ctx)
          -> Result<Encoder> {
        auto result = writer.update_tracks(*shared, ctx);
        if (!result.ok()) {
          return Result<Encoder>::failure(result.error());
        }
        return Result<Encoder>::success(encode_tracks(std::move(result.value())));
      });
  push_pending(L, std::move(pending));
  return 1;
}

int lua_delete_tracks(lua_State *L) {
  HandlePtr handle;
  std::shared_ptr<Impl> impl;
  if (const int rc = check_handle(L, handle, impl)) {
    return rc;
  }
  if (lua_gettop(L) < 2) {
    return reject_code(L, ErrorCode::InvalidRequest,
                       "delete_tracks 需要 ref 数组");
  }
  std::string error;
  std::vector<SourceRef> refs;
  if (!read_ref_array(sol::stack::get<sol::object>(L, 2), EntityType::Track,
                      handle->library_id, refs, error)) {
    return reject_code(L, ErrorCode::InvalidRequest, error);
  }
  auto shared = std::make_shared<std::vector<TrackRef>>(std::move(refs));
  auto pending = impl->start_writer(
      handle, CapabilityId::LibraryWrite,
      [shared](LibraryWriter &writer, const CallContext &ctx)
          -> Result<Encoder> {
        const auto status = writer.delete_tracks(*shared, ctx);
        if (!status.ok()) {
          return Result<Encoder>::failure(status.error());
        }
        return Result<Encoder>::success(encode_ok());
      });
  push_pending(L, std::move(pending));
  return 1;
}

int lua_create_albums(lua_State *L) {
  HandlePtr handle;
  std::shared_ptr<Impl> impl;
  if (const int rc = check_handle(L, handle, impl)) {
    return rc;
  }
  sol::table array;
  if (!read_table_arg(L, 2, array)) {
    return reject_code(L, ErrorCode::InvalidRequest,
                       "create_albums 需要专辑数组");
  }
  std::string error;
  std::vector<AlbumCreate> inputs;
  const std::string library_id = handle->library_id;
  if (!read_input_array<AlbumCreate>(
          array,
          [&library_id](const sol::table &item, AlbumCreate &value,
                        std::string &out) {
            return read_album_create(item, library_id, value, out);
          },
          inputs, error)) {
    return reject_code(L, ErrorCode::InvalidRequest, error);
  }
  auto shared = std::make_shared<std::vector<AlbumCreate>>(std::move(inputs));
  auto pending = impl->start_writer(
      handle, CapabilityId::LibraryWrite,
      [shared](LibraryWriter &writer, const CallContext &ctx)
          -> Result<Encoder> {
        auto result = writer.create_albums(*shared, ctx);
        if (!result.ok()) {
          return Result<Encoder>::failure(result.error());
        }
        return Result<Encoder>::success(encode_albums(std::move(result.value())));
      });
  push_pending(L, std::move(pending));
  return 1;
}

int lua_update_albums(lua_State *L) {
  HandlePtr handle;
  std::shared_ptr<Impl> impl;
  if (const int rc = check_handle(L, handle, impl)) {
    return rc;
  }
  sol::table array;
  if (!read_table_arg(L, 2, array)) {
    return reject_code(L, ErrorCode::InvalidRequest,
                       "update_albums 需要更新数组");
  }
  std::string error;
  std::vector<AlbumUpdate> inputs;
  const std::string library_id = handle->library_id;
  if (!read_input_array<AlbumUpdate>(
          array,
          [&library_id](const sol::table &item, AlbumUpdate &value,
                        std::string &out) {
            return read_album_update(item, library_id, value, out);
          },
          inputs, error)) {
    return reject_code(L, ErrorCode::InvalidRequest, error);
  }
  auto shared = std::make_shared<std::vector<AlbumUpdate>>(std::move(inputs));
  auto pending = impl->start_writer(
      handle, CapabilityId::LibraryWrite,
      [shared](LibraryWriter &writer, const CallContext &ctx)
          -> Result<Encoder> {
        auto result = writer.update_albums(*shared, ctx);
        if (!result.ok()) {
          return Result<Encoder>::failure(result.error());
        }
        return Result<Encoder>::success(encode_albums(std::move(result.value())));
      });
  push_pending(L, std::move(pending));
  return 1;
}

int lua_delete_albums(lua_State *L) {
  HandlePtr handle;
  std::shared_ptr<Impl> impl;
  if (const int rc = check_handle(L, handle, impl)) {
    return rc;
  }
  if (lua_gettop(L) < 2) {
    return reject_code(L, ErrorCode::InvalidRequest,
                       "delete_albums 需要 ref 数组");
  }
  std::string error;
  std::vector<SourceRef> refs;
  if (!read_ref_array(sol::stack::get<sol::object>(L, 2), EntityType::Album,
                      handle->library_id, refs, error)) {
    return reject_code(L, ErrorCode::InvalidRequest, error);
  }
  auto shared = std::make_shared<std::vector<AlbumRef>>(std::move(refs));
  auto pending = impl->start_writer(
      handle, CapabilityId::LibraryWrite,
      [shared](LibraryWriter &writer, const CallContext &ctx)
          -> Result<Encoder> {
        const auto status = writer.delete_albums(*shared, ctx);
        if (!status.ok()) {
          return Result<Encoder>::failure(status.error());
        }
        return Result<Encoder>::success(encode_ok());
      });
  push_pending(L, std::move(pending));
  return 1;
}

int lua_create_artists(lua_State *L) {
  HandlePtr handle;
  std::shared_ptr<Impl> impl;
  if (const int rc = check_handle(L, handle, impl)) {
    return rc;
  }
  sol::table array;
  if (!read_table_arg(L, 2, array)) {
    return reject_code(L, ErrorCode::InvalidRequest,
                       "create_artists 需要艺术家数组");
  }
  std::string error;
  std::vector<ArtistCreate> inputs;
  if (!read_input_array<ArtistCreate>(
          array,
          [](const sol::table &item, ArtistCreate &value, std::string &out) {
            return read_artist_create(item, value, out);
          },
          inputs, error)) {
    return reject_code(L, ErrorCode::InvalidRequest, error);
  }
  auto shared = std::make_shared<std::vector<ArtistCreate>>(std::move(inputs));
  auto pending = impl->start_writer(
      handle, CapabilityId::LibraryWrite,
      [shared](LibraryWriter &writer, const CallContext &ctx)
          -> Result<Encoder> {
        auto result = writer.create_artists(*shared, ctx);
        if (!result.ok()) {
          return Result<Encoder>::failure(result.error());
        }
        return Result<Encoder>::success(encode_artists(std::move(result.value())));
      });
  push_pending(L, std::move(pending));
  return 1;
}

int lua_update_artists(lua_State *L) {
  HandlePtr handle;
  std::shared_ptr<Impl> impl;
  if (const int rc = check_handle(L, handle, impl)) {
    return rc;
  }
  sol::table array;
  if (!read_table_arg(L, 2, array)) {
    return reject_code(L, ErrorCode::InvalidRequest,
                       "update_artists 需要更新数组");
  }
  std::string error;
  std::vector<ArtistUpdate> inputs;
  const std::string library_id = handle->library_id;
  if (!read_input_array<ArtistUpdate>(
          array,
          [&library_id](const sol::table &item, ArtistUpdate &value,
                        std::string &out) {
            return read_artist_update(item, library_id, value, out);
          },
          inputs, error)) {
    return reject_code(L, ErrorCode::InvalidRequest, error);
  }
  auto shared = std::make_shared<std::vector<ArtistUpdate>>(std::move(inputs));
  auto pending = impl->start_writer(
      handle, CapabilityId::LibraryWrite,
      [shared](LibraryWriter &writer, const CallContext &ctx)
          -> Result<Encoder> {
        auto result = writer.update_artists(*shared, ctx);
        if (!result.ok()) {
          return Result<Encoder>::failure(result.error());
        }
        return Result<Encoder>::success(encode_artists(std::move(result.value())));
      });
  push_pending(L, std::move(pending));
  return 1;
}

int lua_delete_artists(lua_State *L) {
  HandlePtr handle;
  std::shared_ptr<Impl> impl;
  if (const int rc = check_handle(L, handle, impl)) {
    return rc;
  }
  if (lua_gettop(L) < 2) {
    return reject_code(L, ErrorCode::InvalidRequest,
                       "delete_artists 需要 ref 数组");
  }
  std::string error;
  std::vector<SourceRef> refs;
  if (!read_ref_array(sol::stack::get<sol::object>(L, 2), EntityType::Artist,
                      handle->library_id, refs, error)) {
    return reject_code(L, ErrorCode::InvalidRequest, error);
  }
  auto shared = std::make_shared<std::vector<ArtistRef>>(std::move(refs));
  auto pending = impl->start_writer(
      handle, CapabilityId::LibraryWrite,
      [shared](LibraryWriter &writer, const CallContext &ctx)
          -> Result<Encoder> {
        const auto status = writer.delete_artists(*shared, ctx);
        if (!status.ok()) {
          return Result<Encoder>::failure(status.error());
        }
        return Result<Encoder>::success(encode_ok());
      });
  push_pending(L, std::move(pending));
  return 1;
}

int lua_set_track_lyrics(lua_State *L) {
  HandlePtr handle;
  std::shared_ptr<Impl> impl;
  if (const int rc = check_handle(L, handle, impl)) {
    return rc;
  }
  if (lua_gettop(L) < 3) {
    return reject_code(L, ErrorCode::InvalidRequest,
                       "set_track_lyrics 需要 ref 与歌词");
  }
  std::string error;
  SourceRef ref;
  if (!read_ref(sol::stack::get<sol::object>(L, 2), EntityType::Track,
                handle->library_id, ref, error)) {
    return reject_code(L, ErrorCode::InvalidRequest, error);
  }
  TrackLyricsUpdate update;
  update.ref = std::move(ref);
  const sol::object text = sol::stack::get<sol::object>(L, 3);
  if (is_false(text)) {
    update.text = std::nullopt;
  } else {
    std::string value;
    if (!read_string(text, value)) {
      return reject_code(L, ErrorCode::InvalidRequest,
                         "歌词必须是字符串或 false");
    }
    if (value.empty()) {
      update.text = std::nullopt;
    } else {
      update.text = std::move(value);
    }
  }
  auto shared =
      std::make_shared<std::vector<TrackLyricsUpdate>>(1, std::move(update));
  auto pending = impl->start_writer(
      handle, CapabilityId::LibraryWrite,
      [shared](LibraryWriter &writer, const CallContext &ctx)
          -> Result<Encoder> {
        auto result = writer.set_track_lyrics(*shared, ctx);
        if (!result.ok()) {
          return Result<Encoder>::failure(result.error());
        }
        return Result<Encoder>::success(encode_tracks(std::move(result.value())));
      });
  push_pending(L, std::move(pending));
  return 1;
}

int lua_search(lua_State *L) {
  HandlePtr handle;
  std::shared_ptr<Impl> impl;
  if (const int rc = check_handle(L, handle, impl)) {
    return rc;
  }
  sol::table query;
  if (!read_table_arg(L, 2, query)) {
    return reject_code(L, ErrorCode::InvalidRequest, "search 需要查询表");
  }
  std::string error;
  media_library::SearchQuery parsed;
  if (!read_search_query(query, parsed, error)) {
    return reject_code(L, ErrorCode::InvalidRequest, error);
  }
  auto shared =
      std::make_shared<media_library::SearchQuery>(std::move(parsed));
  auto pending = impl->start_search(
      handle,
      [shared](Searcher &searcher, const CallContext &ctx) -> Result<Encoder> {
        auto result = searcher.search(*shared, ctx);
        if (!result.ok()) {
          return Result<Encoder>::failure(result.error());
        }
        return Result<Encoder>::success(encode_page(std::move(result.value())));
      });
  push_pending(L, std::move(pending));
  return 1;
}

// ---------------------------------------------------------------------------
// host.library.list / open

int lua_library_list(lua_State *L) {
  const ContextPtr context = context_from_upvalue(L);
  const auto impl = context ? context->impl.lock() : nullptr;
  if (!impl || !impl->registry_) {
    return reject_code(L, ErrorCode::Internal, "库模块不可用");
  }
  const auto registrations = impl->registry_->list();
  sol::state_view view(L);
  sol::table out =
      view.create_table(static_cast<int>(registrations.size()), 0);
  int index = 1;
  for (const auto &registration : registrations) {
    sol::table item = view.create_table(0, 8);
    item["id"] = registration.library_id;
    item["name"] = registration.display_name;
    item["platform"] =
        std::string(media_library::platform_kind_name(registration.platform));
    item["enabled"] = registration.enabled;
    const auto health = impl->registry_->health(registration.library_id);
    item["health"] =
        std::string(media_library::health_state_name(health.state));
    if (health.reason.has_value()) {
      item["health_reason"] = std::string(error_code_name(*health.reason));
    }
    sol::table supported = view.create_table();
    sol::table available = view.create_table();
    int supported_index = 1;
    int available_index = 1;
    if (const auto capabilities =
            impl->registry_->capabilities(registration.library_id);
        capabilities.has_value()) {
      for (const auto &state : capabilities->items) {
        if (!state.supported) {
          continue;
        }
        supported[supported_index++] = capability_wire(state.id);
        if (state.available) {
          available[available_index++] = capability_wire(state.id);
        }
      }
    }
    item["supported"] = supported;
    item["available"] = available;
    out[index++] = item;
  }
  push_value(view, out);
  return 1;
}

int lua_library_open(lua_State *L) {
  const ContextPtr context = context_from_upvalue(L);
  const auto impl = context ? context->impl.lock() : nullptr;
  if (!impl || !impl->registry_) {
    return reject_code(L, ErrorCode::Internal, "库模块不可用");
  }
  if (lua_gettop(L) < 1 || lua_type(L, 1) != LUA_TSTRING) {
    return reject_code(L, ErrorCode::InvalidRequest,
                       "library.open 需要库 id 字符串");
  }
  std::string library_id = lua_tostring(L, 1);
  if (library_id.empty()) {
    return reject_code(L, ErrorCode::InvalidRequest, "库 id 不能为空");
  }
  std::vector<CapabilityId> granted;
  if (lua_gettop(L) >= 2 && !lua_isnil(L, 2)) {
    if (lua_type(L, 2) != LUA_TTABLE) {
      return reject_code(L, ErrorCode::InvalidRequest,
                         "能力参数必须是由能力名组成的数组");
    }
    const sol::table array = sol::stack::get<sol::table>(L, 2);
    for (std::size_t i = 1; i <= array.size(); ++i) {
      std::string name;
      if (!read_string(array[i], name)) {
        return reject_code(L, ErrorCode::InvalidRequest,
                           "能力参数必须是由能力名组成的数组");
      }
      const auto capability = media_library::parse_capability(name);
      if (!capability.has_value()) {
        return reject_code(L, ErrorCode::InvalidRequest,
                           "未知能力 '" + name + "'");
      }
      if (std::find(granted.begin(), granted.end(), *capability) ==
          granted.end()) {
        granted.push_back(*capability);
      }
    }
  }

  const auto library = impl->registry_->library(library_id);
  if (!library) {
    return reject_code(L, ErrorCode::NotFound, "库不存在");
  }
  const auto capabilities = library->capabilities();
  for (const auto capability : granted) {
    const std::string wire = capability_wire(capability);
    if (!capabilities.supports(capability)) {
      return reject_code(L, ErrorCode::Unsupported,
                         "库不支持能力 '" + wire + "'", false);
    }
    if (!capabilities.available(capability)) {
      return reject_code(L, ErrorCode::Unsupported,
                         "库能力当前不可用 '" + wire + "'", false);
    }
  }

  const auto identity = library->identity();
  auto handle = std::make_shared<HandleState>();
  handle->library = library;
  handle->library_id = identity.library_id;
  handle->display_name = identity.display_name;
  handle->platform = identity.platform;
  handle->granted = std::move(granted);
  handle->impl = impl;
  handle->state = context->state;
  push_handle(L, std::move(handle));
  lua_pushnil(L);
  return 2;
}

// ---------------------------------------------------------------------------
// Impl

} // namespace

Impl::Impl(std::shared_ptr<LibraryRegistry> registry,
           LibraryRegistryModule::Options options)
    : registry_(std::move(registry)), options_(options) {
  pool_ = make_task_pool(TaskPoolOptions{options_.threads, options_.queue,
                                         std::nullopt});
}

Status Impl::install(const PluginModuleContext &ctx) {
  if (!registry_ || !ctx.executor || ctx.lua.lua_state() == nullptr ||
      !ctx.host_table.valid()) {
    return Status::failure(
        Error::make(ErrorCode::Internal, "无效的库模块上下文"));
  }
  auto state = std::make_shared<PluginState>();
  state->plugin_id = ctx.plugin_id;
  state->executor = ctx.executor;
  state->max_pending = options_.max_pending_per_plugin;
  {
    std::lock_guard<std::mutex> lock(states_mutex_);
    if (closed_.load()) {
      return Status::failure(Error::make(ErrorCode::Internal, "库模块已关闭"));
    }
    if (states_.count(ctx.plugin_id) != 0) {
      return Status::failure(
          Error::make(ErrorCode::Internal, "该插件已安装 host.library"));
    }
    states_.emplace(ctx.plugin_id, state);
  }

  try {
    lua_State *L = ctx.lua.lua_state();
    ensure_metatables(L);
    auto context = std::make_shared<ModuleContext>();
    context->impl = weak_from_this();
    context->state = state;
    lua_newtable(L);
    push_context(L, context);
    lua_pushcclosure(L, lua_library_list, 1);
    lua_setfield(L, -2, "list");
    push_context(L, context);
    lua_pushcclosure(L, lua_library_open, 1);
    lua_setfield(L, -2, "open");
    sol::table host = ctx.host_table;
    host["library"] = sol::stack::pop<sol::object>(L);
  } catch (...) {
    std::lock_guard<std::mutex> lock(states_mutex_);
    states_.erase(ctx.plugin_id);
    return Status::failure(
        Error::make(ErrorCode::Internal, "无法安装 host.library"));
  }
  return Status::success();
}

void Impl::cancel_state(PluginState &state) {
  std::vector<std::weak_ptr<PendingCall>> pendings;
  {
    std::lock_guard<std::mutex> lock(state.mutex);
    state.closed = true;
    pendings.swap(state.pendings);
  }
  for (const auto &weak : pendings) {
    if (auto pending = weak.lock()) {
      pending->cancel();
    }
  }
}

void Impl::stop() noexcept {
  if (closed_.exchange(true)) {
    return;
  }
  std::map<std::string, std::shared_ptr<PluginState>> states;
  {
    std::lock_guard<std::mutex> lock(states_mutex_);
    states.swap(states_);
  }
  for (auto &[id, state] : states) {
    (void)id;
    cancel_state(*state);
  }
  try {
    if (pool_) {
      pool_->stop();
    }
  } catch (...) {
  }
}

std::shared_ptr<PendingCall>
Impl::submit_work(const HandlePtr &handle,
                  std::function<void(const CallContext &, PendingCall &)> work) {
  const auto state = handle->state.lock();
  auto counted = std::make_shared<std::atomic<bool>>(false);
  std::weak_ptr<PluginState> weak_state = state;
  auto pending = std::make_shared<PendingCall>(
      state ? state->executor : nullptr, [weak_state, counted] {
        if (!counted->load()) {
          return;
        }
        if (auto current = weak_state.lock()) {
          std::lock_guard<std::mutex> lock(current->mutex);
          if (current->inflight > 0) {
            --current->inflight;
          }
        }
      });

  if (!state) {
    pending->fail(Error::make(ErrorCode::Cancelled, "库句柄已失效"));
    return pending;
  }
  {
    std::lock_guard<std::mutex> lock(handle->mutex);
    if (handle->closed) {
      pending->fail(Error::make(ErrorCode::Cancelled, "库句柄已关闭"));
      return pending;
    }
  }
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->closed || !state->executor || !state->executor->alive()) {
      pending->fail(unavailable_error("库模块已停止"));
      return pending;
    }
    if (state->inflight >= state->max_pending) {
      pending->fail(unavailable_error("库操作请求已达上限，稍后重试"));
      return pending;
    }
    ++state->inflight;
    counted->store(true);
    auto &pendings = state->pendings;
    pendings.erase(std::remove_if(pendings.begin(), pendings.end(),
                                  [](const auto &weak) { return weak.expired(); }),
                   pendings.end());
    pendings.push_back(pending);
  }

  const std::weak_ptr<Impl> weak_impl = weak_from_this();
  try {
    const auto outcome = pool_->submit(
        [weak_impl, pending, handle, work](RequestCancel &) {
          const auto impl = weak_impl.lock();
          if (!impl) {
            pending->fail(Error::make(ErrorCode::Cancelled, "库模块已停止"));
            return;
          }
          const CallContext ctx{pending->token(), std::string()};
          try {
            work(ctx, *pending);
          } catch (const std::exception &ex) {
            pending->fail(ErrorCode::Internal,
                          std::string("库操作失败：") + ex.what());
          } catch (...) {
            pending->fail(ErrorCode::Internal, "库操作失败");
          }
        });
    if (outcome != SubmitOutcome::Accepted) {
      pending->fail(unavailable_error("库操作队列已满，稍后重试"));
    }
  } catch (...) {
    pending->fail(Error::make(ErrorCode::Internal, "无法提交库操作"));
  }

  state->executor->track(pending);
  state->executor->bind_coroutine_cleanup(
      [weak_pending = std::weak_ptr<PendingCall>(pending)] {
        if (auto current = weak_pending.lock()) {
          current->cancel();
        }
      });
  return pending;
}

std::shared_ptr<PendingCall>
Impl::start_writer(const HandlePtr &handle, CapabilityId capability,
                   WriterWork work) {
  const std::weak_ptr<Impl> weak_impl = weak_from_this();
  return submit_work(
      handle, [weak_impl, handle, capability, work](const CallContext &ctx,
                                                    PendingCall &pending) {
        const auto impl = weak_impl.lock();
        if (!impl) {
          pending.fail(Error::make(ErrorCode::Cancelled, "库模块已停止"));
          return;
        }
        impl->run_writer(handle, capability, ctx, pending, work);
      });
}

std::shared_ptr<PendingCall> Impl::start_search(const HandlePtr &handle,
                                                SearchWork work) {
  const std::weak_ptr<Impl> weak_impl = weak_from_this();
  return submit_work(handle, [weak_impl, handle, work](const CallContext &ctx,
                                                       PendingCall &pending) {
    const auto impl = weak_impl.lock();
    if (!impl) {
      pending.fail(Error::make(ErrorCode::Cancelled, "库模块已停止"));
      return;
    }
    impl->run_search(handle, ctx, pending, work);
  });
}

void Impl::run_writer(const HandlePtr &handle, CapabilityId capability,
                      const CallContext &ctx, PendingCall &pending,
                      const WriterWork &work) {
  if (ctx.stopped()) {
    pending.fail(ctx.stop_error());
    return;
  }
  auto lease_result =
      registry_->acquire(handle->library_id, capability, monotonic_ms(), ctx);
  if (!lease_result.ok()) {
    pending.fail(lease_result.error());
    return;
  }
  auto lease = std::move(lease_result.value());
  auto writer = lease.library()->capability<LibraryWriter>();
  if (!writer.has_value()) {
    const auto error = unsupported_error("该库不支持写入能力", "library_write");
    lease.finish(error);
    pending.fail(error);
    return;
  }
  try {
    auto result = work(writer->get(), ctx);
    if (!result.ok()) {
      lease.finish(result.error());
      pending.fail(result.error());
      return;
    }
    lease.finish(std::nullopt);
    pending.succeed(std::move(result.value()));
  } catch (const std::exception &ex) {
    const auto error =
        Error::make(ErrorCode::Internal, std::string("库写入失败：") + ex.what());
    lease.finish(error);
    pending.fail(error);
  } catch (...) {
    const auto error = Error::make(ErrorCode::Internal, "库写入失败");
    lease.finish(error);
    pending.fail(error);
  }
}

void Impl::run_search(const HandlePtr &handle, const CallContext &ctx,
                      PendingCall &pending, const SearchWork &work) {
  if (ctx.stopped()) {
    pending.fail(ctx.stop_error());
    return;
  }
  auto lease_result = registry_->acquire(handle->library_id, CapabilityId::Search,
                                         monotonic_ms(), ctx);
  if (!lease_result.ok()) {
    pending.fail(lease_result.error());
    return;
  }
  auto lease = std::move(lease_result.value());
  auto searcher = lease.library()->capability<Searcher>();
  if (!searcher.has_value()) {
    const auto error = unsupported_error("该库不支持搜索能力", "search");
    lease.finish(error);
    pending.fail(error);
    return;
  }
  try {
    auto result = work(searcher->get(), ctx);
    if (!result.ok()) {
      lease.finish(result.error());
      pending.fail(result.error());
      return;
    }
    lease.finish(std::nullopt);
    pending.succeed(std::move(result.value()));
  } catch (const std::exception &ex) {
    const auto error =
        Error::make(ErrorCode::Internal, std::string("库搜索失败：") + ex.what());
    lease.finish(error);
    pending.fail(error);
  } catch (...) {
    const auto error = Error::make(ErrorCode::Internal, "库搜索失败");
    lease.finish(error);
    pending.fail(error);
  }
}

// ---------------------------------------------------------------------------
// LibraryRegistryModule

LibraryRegistryModule::LibraryRegistryModule(
    std::shared_ptr<media_library::LibraryRegistry> registry)
    : impl_(std::make_shared<Impl>(std::move(registry), Options{})) {}

LibraryRegistryModule::LibraryRegistryModule(
    std::shared_ptr<media_library::LibraryRegistry> registry, Options options)
    : impl_(std::make_shared<Impl>(std::move(registry), options)) {}

LibraryRegistryModule::~LibraryRegistryModule() { close(); }

Status LibraryRegistryModule::install(const PluginModuleContext &ctx) {
  return impl_->install(ctx);
}

Status LibraryRegistryModule::commit(const PluginModuleContext &ctx) {
  (void)ctx;
  return Status::success();
}

void LibraryRegistryModule::discard(const PluginModuleContext &ctx) noexcept {
  try {
    std::shared_ptr<PluginState> state;
    {
      std::lock_guard<std::mutex> lock(impl_->states_mutex_);
      const auto it = impl_->states_.find(ctx.plugin_id);
      if (it != impl_->states_.end()) {
        state = it->second;
        impl_->states_.erase(it);
      }
    }
    if (state) {
      impl_->cancel_state(*state);
    }
  } catch (...) {
  }
}

void LibraryRegistryModule::close() noexcept {
  if (impl_) {
    impl_->stop();
  }
}


} // namespace musicd::plugin
