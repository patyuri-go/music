#include "providers/local/local_library.h"

#include "core/config.h"
#include "db/db.h"
#include "db/schema.h"

#include "core/json_util.h"
#include "cache/artwork_cache.h"
#include "cache/metadata_cache.h"
#include "io/byte_io.h"
#include "media/metadata.h"
#include "media/source_ref.h"
#include "providers/netease/lyric_parser.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace media_library {
namespace {

// 搜索游标就是聚合流里的十进制偏移，与网易云库同一约定；空/非法一律当 0。
int search_offset(const std::optional<std::string> &cursor) {
  if (!cursor.has_value() || cursor->empty()) {
    return 0;
  }
  int parsed = 0;
  const char *begin = cursor->data();
  const char *end = begin + cursor->size();
  const auto result = std::from_chars(begin, end, parsed);
  if (result.ec != std::errc() || result.ptr != end || parsed < 0) {
    return 0;
  }
  return parsed;
}

std::string lower(std::string text) {
  std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return text;
}

std::string mime_for(const std::string &format) {
  const std::string lower_format = lower(format);
  if (lower_format == "flac") {
    return "audio/flac";
  }
  if (lower_format == "mp3") {
    return "audio/mpeg";
  }
  if (lower_format == "m4a" || lower_format == "aac") {
    return "audio/mp4";
  }
  if (lower_format == "ogg" || lower_format == "opus") {
    return "audio/ogg";
  }
  if (lower_format == "wav") {
    return "audio/wav";
  }
  return "application/octet-stream";
}

// CallContext 的 deadline 与 steady_clock 同一时基；探测超时取剩余时间，
// 至少 1ms，避免 deadline 已过时把 0 传给 libcurl（0 表示不限制）。
bool contains_name(const std::vector<ArtistLink> &links,
                   const std::string &name) {
  const std::string needle = lower(name);
  return std::any_of(links.begin(), links.end(), [&](const ArtistLink &link) {
    return lower(link.name) == needle;
  });
}

bool contains_name(const std::vector<AlbumArtistLink> &links,
                   const std::string &name) {
  const std::string needle = lower(name);
  return std::any_of(
      links.begin(), links.end(),
      [&](const AlbumArtistLink &link) { return lower(link.name) == needle; });
}

// 结果集按列取值。列不存在时当作 NULL，避免调用方到处做越界判断。
const db::Cell &cell_at(const db::Row &row, std::size_t index) {
  static const db::Cell kNull{db::Null{}};
  return index < row.size() ? row[index] : kNull;
}

bool is_null_at(const db::Row &row, std::size_t index) {
  return cell_at(row, index).is_null();
}

std::int64_t int_at(const db::Row &row, std::size_t index) {
  const db::Cell &cell = cell_at(row, index);
  if (const auto *value = std::get_if<std::int64_t>(&cell.value)) {
    return *value;
  }
  if (const auto *value = std::get_if<double>(&cell.value)) {
    return static_cast<std::int64_t>(*value);
  }
  if (const auto *value = std::get_if<std::string>(&cell.value)) {
    try {
      return std::stoll(*value);
    } catch (const std::exception &) {
      return 0;
    }
  }
  return 0;
}

std::string text_at(const db::Row &row, std::size_t index) {
  const db::Cell &cell = cell_at(row, index);
  if (const auto *value = std::get_if<std::string>(&cell.value)) {
    return *value;
  }
  if (const auto *value = std::get_if<std::int64_t>(&cell.value)) {
    return std::to_string(*value);
  }
  if (const auto *value = std::get_if<double>(&cell.value)) {
    return std::to_string(*value);
  }
  return {};
}

constexpr const char *kWriterRootName = "__local_library_writer__";
constexpr const char *kWriterRootPath =
    "https://musicd.invalid/local-library-writer";
constexpr const char *kWriterRootType = "library_writer";

std::string trim_copy(std::string text) {
  const auto not_space = [](unsigned char c) { return !std::isspace(c); };
  const auto begin = std::find_if(text.begin(), text.end(), not_space);
  const auto end = std::find_if(text.rbegin(), text.rend(), not_space).base();
  if (begin >= end) {
    return {};
  }
  return std::string(begin, end);
}

bool has_text(const std::string &text) {
  return !trim_copy(text).empty();
}

Error make_ref_error(const std::string &library_id, ErrorCode code,
                     std::string message) {
  Error error = Error::make(code, std::move(message));
  error.library_id = library_id;
  return error;
}

Result<int> checked_ref_id(const LocalLibrary &library,
                           const std::string &library_id, const SourceRef &ref,
                           EntityType expected, const char *what) {
  if (ref.library_id != library_id || ref.entity_type != expected) {
    return Result<int>::failure(make_ref_error(
        library_id, ErrorCode::InvalidRequest,
        std::string("invalid ") + what + " reference: " + to_string(ref)));
  }
  const auto id = library.internal_id_of(ref);
  if (!id) {
    return Result<int>::failure(make_ref_error(
        library_id, ErrorCode::InvalidRequest,
        std::string("invalid ") + what + " reference: " + to_string(ref)));
  }
  return Result<int>::success(*id);
}

db::Value nullable_int(const std::optional<int> &value) {
  if (!value) {
    return db::Value{db::Null{}};
  }
  return db::Value{static_cast<std::int64_t>(*value)};
}

db::Value nullable_string(const std::optional<std::string> &value) {
  if (!value) {
    return db::Value{db::Null{}};
  }
  return db::Value{*value};
}

bool link_member_exists_as(db::Session &session, const std::string &library_id,
                           EntityType type, const std::string &entity_id) {
  const auto result = session.query(
      schema::sql::kEntityLinkMemberExists,
      {library_id, std::string(entity_type_name(type)), entity_id});
  return !result.rows.empty();
}

bool link_member_exists(db::Session &session, const SourceRef &ref) {
  return link_member_exists_as(session, ref.library_id, ref.entity_type,
                               ref.entity_id);
}

} // namespace

LocalLibrary::LocalLibrary(std::string library_id, std::string display_name,
                           SessionProvider session_provider,
                           std::shared_ptr<CacheLibrary> cache,
                           std::shared_ptr<IMetadataCache> metadata_cache,
                           std::chrono::milliseconds metadata_ttl,
                           std::shared_ptr<storage::IStorageReader> storage)
    : library_id_(std::move(library_id)),
      display_name_(std::move(display_name)),
      session_provider_(std::move(session_provider)),
      cache_library_(std::move(cache)),
      storage_(std::move(storage)),
      metadata_cache_(std::move(metadata_cache)),
      metadata_ttl_(metadata_ttl) {
  if (!session_provider_) {
    throw std::invalid_argument("LocalLibrary requires a session provider");
  }
}

void LocalLibrary::set_cache_library(std::shared_ptr<CacheLibrary> cache) {
  cache_library_ = std::move(cache);
}

void LocalLibrary::initialize() {
  auto self = shared_from_this();
  register_capability<CatalogReader>(self);
  register_capability<CatalogLister>(self);
  register_capability<Searcher>(self);
  register_capability<StreamResolver>(self);
  register_capability<LyricsProvider>(self);
  register_capability<ArtworkProvider>(self);
  register_capability<ArtworkBytes>(self);
  register_capability<LibraryWriter>(self);
}

LibraryIdentity LocalLibrary::identity() const {
  return LibraryIdentity{library_id_, display_name_, "local"};
}

CapabilitySet LocalLibrary::capabilities() const {
  CapabilitySet set;
  const auto add = [&set](CapabilityId id, bool supported) {
    CapabilityState state;
    state.id = id;
    state.supported = supported;
    state.available = supported;
    set.items.push_back(std::move(state));
  };
  add(CapabilityId::CatalogRead, true);
  add(CapabilityId::CatalogList, true);
  add(CapabilityId::Search, true);
  add(CapabilityId::StreamResolve, true);
  add(CapabilityId::LyricsRead, true);
  add(CapabilityId::ArtworkRead, true);
  add(CapabilityId::PlaylistRead, false);
  add(CapabilityId::PlaylistWrite, false);
  add(CapabilityId::FavoriteRead, false);
  add(CapabilityId::FavoriteWrite, false);
  add(CapabilityId::LibraryWrite, true);
  add(CapabilityId::Auth, false);
  return set;
}

void LocalLibrary::close() noexcept {}

SourceRef LocalLibrary::ref_for(EntityType type, int internal_id) {
  return SourceRef{library_id_, type, std::to_string(internal_id)};
}

std::optional<SourceRef> LocalLibrary::ref_for_compat(EntityType type,
                                                      int internal_id) {
  if (internal_id <= 0) {
    return std::nullopt;
  }
  return ref_for(type, internal_id);
}

std::optional<std::string>
LocalLibrary::entity_id_of(EntityType type, int internal_id) const {
  if (type == EntityType::Track) {
    const auto row = repo::TrackRepo(db()).byId(internal_id);
    if (row && !row->entity_id.empty()) {
      return row->entity_id;
    }
  } else if (type == EntityType::Album) {
    const auto row = repo::AlbumRepo(db()).byId(internal_id);
    if (row && !row->entity_id.empty()) {
      return row->entity_id;
    }
  }
  return std::nullopt;
}

std::optional<int> LocalLibrary::internal_id_of(const SourceRef &ref) const {
  if (ref.library_id != library_id_ || ref.entity_id.empty()) {
    return std::nullopt;
  }
  // 对外 id 就是本地库主键的十进制文本：只接受规范形式，避免同一实体
  // 出现 "1" / "01" 两种引用。
  if (ref.entity_id.size() > 1 && ref.entity_id.front() == '0') {
    return std::nullopt;
  }
  for (const char c : ref.entity_id) {
    if (!std::isdigit(static_cast<unsigned char>(c))) {
      return std::nullopt;
    }
  }
  int value = 0;
  const char *begin = ref.entity_id.data();
  const char *end = begin + ref.entity_id.size();
  const auto parsed = std::from_chars(begin, end, value);
  if (parsed.ec != std::errc{} || parsed.ptr != end || value <= 0) {
    return std::nullopt;
  }
  return value;
}

std::vector<std::string> LocalLibrary::genres_of(int track_id) const {
  const auto result = db().query(
      "SELECT g.name FROM track_genre tg JOIN genre g ON g.id = tg.genre_id "
      "WHERE tg.track_id = ? ORDER BY g.name",
      {static_cast<std::int64_t>(track_id)});
  std::vector<std::string> out;
  out.reserve(result.rows.size());
  for (const auto &row : result.rows) {
    out.push_back(text_at(row, 0));
  }
  return out;
}

std::optional<repo::Album>
LocalLibrary::album_of(const repo::Track &row) const {
  if (row.album_id <= 0) {
    return std::nullopt;
  }
  repo::AlbumRepo albums(db());
  return albums.byId(row.album_id);
}

Track LocalLibrary::build_track(const repo::Track &row) {
  Track track;
  track.ref = ref_for(EntityType::Track, row.id);
  track.title = row.title;
  track.duration_ms = row.duration_ms;
  track.track_no = row.track_no;
  track.disc_no = row.disc_no;
  track.genres = genres_of(row.id);
  track.user_data.play_count = row.play_count;
  track.user_data.last_played = row.last_played;
  track.user_data.rating = row.rating;
  track.user_data.added_at = row.added_at;
  track.audio.bitrate_kbps = row.bitrate;
  track.audio.sample_rate = row.sample_rate;
  track.audio.channels = row.channels;
  track.audio.format = row.format;
  track.audio.size_bytes = row.size_bytes;

  repo::ArtistRepo artists(db());
  for (const int artist_id : row.artist_ids) {
    if (const auto artist = artists.byId(artist_id)) {
      track.artists.push_back(
          ArtistLink{ref_for(EntityType::Artist, artist_id), artist->name});
    }
  }

  if (const auto album = album_of(row)) {
    track.album = AlbumLink{ref_for(EntityType::Album, album->id), album->name};
    track.year = album->year;
    repo::AlbumRepo albums(db());
    for (const int artist_id : albums.artistIdsByAlbumId(album->id)) {
      if (const auto artist = artists.byId(artist_id)) {
        track.album_artists.push_back(AlbumArtistLink{
            ref_for(EntityType::AlbumArtist, artist_id), artist->name});
      }
    }
    if (!album->entity_id.empty()) {
      track.artwork =
          ArtworkRef{ref_for(EntityType::Album, album->id), "primary"};
    }
  }

  track.lyrics_available =
      !db().query("SELECT 1 FROM track_lyrics WHERE track_id = ? AND "
                  "text <> ''",
                  {static_cast<std::int64_t>(row.id)})
           .empty();

  return track;
}

Album LocalLibrary::build_album(const repo::Album &row) {
  Album album;
  album.ref = ref_for(EntityType::Album, row.id);
  album.title = row.name;
  album.year = row.year;

  repo::ArtistRepo artists(db());
  for (const int artist_id : row.artist_ids) {
    if (const auto artist = artists.byId(artist_id)) {
      album.artists.push_back(AlbumArtistLink{
          ref_for(EntityType::AlbumArtist, artist_id), artist->name});
    }
  }

  if (!row.entity_id.empty()) {
    album.artwork = ArtworkRef{album.ref, "primary"};
  }
  return album;
}

Artist LocalLibrary::build_artist(const repo::Artist &row) {
  Artist artist;
  artist.ref = ref_for(EntityType::Artist, row.id);
  artist.name = row.name;
  artist.sort_name = row.sort_name;
  const CoverSource cover = cover_source_of(artist.ref);
  if (!cover.entity_id.empty()) {
    artist.artwork = ArtworkRef{artist.ref, "primary"};
  }
  return artist;
}

std::vector<Track>
LocalLibrary::build_tracks(const std::vector<repo::Track> &rows) {
  std::vector<Track> out;
  if (rows.empty()) {
    return out;
  }
  out.reserve(rows.size());

  db::ParamList track_ids;
  track_ids.reserve(rows.size());
  std::vector<int> album_ids;
  std::unordered_set<int> seen_albums;
  for (const repo::Track &row : rows) {
    track_ids.push_back(static_cast<std::int64_t>(row.id));
    if (row.album_id > 0 && seen_albums.insert(row.album_id).second) {
      album_ids.push_back(row.album_id);
    }
  }
  const std::string track_in = schema::sql::placeholders(rows.size());

  std::unordered_map<int, std::vector<std::string>> genres;
  for (const db::Row &row :
       db().query("SELECT tg.track_id, g.name FROM track_genre tg "
                  "JOIN genre g ON g.id = tg.genre_id WHERE tg.track_id "
                  "IN (" +
                      track_in + ") ORDER BY tg.track_id, g.name",
                  track_ids)
           .rows) {
    genres[static_cast<int>(int_at(row, 0))].push_back(text_at(row, 1));
  }

  std::unordered_map<int, std::vector<ArtistLink>> track_artists;
  for (const db::Row &row :
       db().query("SELECT ta.track_id, a.id, a.name FROM track_artist ta "
                  "JOIN artist a ON a.id = ta.artist_id WHERE ta.track_id "
                  "IN (" +
                      track_in +
                      ") ORDER BY ta.track_id, ta.position, ta.artist_id",
                  track_ids)
           .rows) {
    track_artists[static_cast<int>(int_at(row, 0))].push_back(ArtistLink{
        ref_for(EntityType::Artist, static_cast<int>(int_at(row, 1))),
        text_at(row, 2)});
  }

  std::unordered_set<int> with_lyrics;
  for (const db::Row &row :
       db().query("SELECT track_id FROM track_lyrics WHERE track_id IN (" +
                      track_in + ") AND text <> ''",
                  track_ids)
           .rows) {
    with_lyrics.insert(static_cast<int>(int_at(row, 0)));
  }

  std::unordered_map<int, repo::Album> albums;
  std::unordered_map<int, std::vector<AlbumArtistLink>> album_artists;
  if (!album_ids.empty()) {
    repo::AlbumRepo album_repo(db());
    for (repo::Album &album : album_repo.byIds(album_ids)) {
      albums.emplace(album.id, std::move(album));
    }

    db::ParamList album_params;
    album_params.reserve(album_ids.size());
    for (const int album_id : album_ids) {
      album_params.push_back(static_cast<std::int64_t>(album_id));
    }
    for (const db::Row &row :
         db().query("SELECT aa.album_id, a.id, a.name FROM album_artist aa "
                    "JOIN artist a ON a.id = aa.artist_id WHERE aa.album_id "
                    "IN (" +
                        schema::sql::placeholders(album_ids.size()) +
                        ") ORDER BY aa.album_id, aa.position, aa.artist_id",
                    album_params)
             .rows) {
      album_artists[static_cast<int>(int_at(row, 0))].push_back(AlbumArtistLink{
          ref_for(EntityType::AlbumArtist, static_cast<int>(int_at(row, 1))),
          text_at(row, 2)});
    }
  }

  for (const repo::Track &row : rows) {
    Track track;
    track.ref = ref_for(EntityType::Track, row.id);
    track.title = row.title;
    track.duration_ms = row.duration_ms;
    track.track_no = row.track_no;
    track.disc_no = row.disc_no;
    const auto genre_it = genres.find(row.id);
    if (genre_it != genres.end()) {
      track.genres = genre_it->second;
    }
    track.user_data.play_count = row.play_count;
    track.user_data.last_played = row.last_played;
    track.user_data.rating = row.rating;
    track.user_data.added_at = row.added_at;
    track.audio.bitrate_kbps = row.bitrate;
    track.audio.sample_rate = row.sample_rate;
    track.audio.channels = row.channels;
    track.audio.format = row.format;
    track.audio.size_bytes = row.size_bytes;

    const auto artist_it = track_artists.find(row.id);
    if (artist_it != track_artists.end()) {
      track.artists = artist_it->second;
    }

    const auto album_it = albums.find(row.album_id);
    if (album_it != albums.end()) {
      const repo::Album &album = album_it->second;
      track.album = AlbumLink{ref_for(EntityType::Album, album.id), album.name};
      track.year = album.year;
      const auto album_artist_it = album_artists.find(album.id);
      if (album_artist_it != album_artists.end()) {
        track.album_artists = album_artist_it->second;
      }
      if (!album.entity_id.empty()) {
        track.artwork =
            ArtworkRef{ref_for(EntityType::Album, album.id), "primary"};
      }
    }

    track.lyrics_available = with_lyrics.count(row.id) != 0;
    out.push_back(std::move(track));
  }
  return out;
}

std::vector<Album>
LocalLibrary::build_albums(const std::vector<repo::Album> &rows) {
  std::vector<Album> out;
  if (rows.empty()) {
    return out;
  }
  out.reserve(rows.size());

  db::ParamList album_params;
  album_params.reserve(rows.size());
  for (const repo::Album &row : rows) {
    album_params.push_back(static_cast<std::int64_t>(row.id));
  }

  std::unordered_map<int, std::vector<AlbumArtistLink>> album_artists;
  for (const db::Row &row :
       db().query("SELECT aa.album_id, a.id, a.name FROM album_artist aa "
                  "JOIN artist a ON a.id = aa.artist_id WHERE aa.album_id "
                  "IN (" +
                      schema::sql::placeholders(rows.size()) +
                      ") ORDER BY aa.album_id, aa.position, aa.artist_id",
                  album_params)
           .rows) {
    album_artists[static_cast<int>(int_at(row, 0))].push_back(AlbumArtistLink{
        ref_for(EntityType::AlbumArtist, static_cast<int>(int_at(row, 1))),
        text_at(row, 2)});
  }

  for (const repo::Album &row : rows) {
    Album album;
    album.ref = ref_for(EntityType::Album, row.id);
    album.title = row.name;
    album.year = row.year;
    const auto artist_it = album_artists.find(row.id);
    if (artist_it != album_artists.end()) {
      album.artists = artist_it->second;
    }
    if (!row.entity_id.empty()) {
      album.artwork = ArtworkRef{album.ref, "primary"};
    }
    out.push_back(std::move(album));
  }
  return out;
}

std::vector<Artist>
LocalLibrary::build_artists(const std::vector<repo::Artist> &rows) {
  std::vector<Artist> out;
  if (rows.empty()) {
    return out;
  }
  out.reserve(rows.size());

  db::ParamList artist_params;
  artist_params.reserve(rows.size());
  for (const repo::Artist &row : rows) {
    artist_params.push_back(static_cast<std::int64_t>(row.id));
  }

  // 与单条 cover_source_of 的语义一致：任一有实体 id 的专辑即可；
  // 批量路径固定取 album id 最小的一张，避免结果随扫描顺序变化。
  std::unordered_set<int> covers;
  for (const db::Row &row :
       db().query("SELECT aa.artist_id FROM album_artist aa "
                  "JOIN album al ON al.id = aa.album_id WHERE "
                  "aa.artist_id IN (" +
                      schema::sql::placeholders(rows.size()) +
                      ") AND al.entity_id IS NOT NULL AND al.entity_id <> '' "
                      "ORDER BY aa.artist_id, al.id",
                  artist_params)
           .rows) {
    covers.insert(static_cast<int>(int_at(row, 0)));
  }

  for (const repo::Artist &row : rows) {
    Artist artist;
    artist.ref = ref_for(EntityType::Artist, row.id);
    artist.name = row.name;
    artist.sort_name = row.sort_name;
    const auto cover_it = covers.find(row.id);
    if (cover_it != covers.end()) {
      artist.artwork = ArtworkRef{artist.ref, "primary"};
    }
    out.push_back(std::move(artist));
  }
  return out;
}

Result<std::vector<TrackBatchItem>>
LocalLibrary::get_tracks(const std::vector<TrackRef> &refs,
                         const CallContext &ctx) {
  using R = Result<std::vector<TrackBatchItem>>;
  for (const TrackRef &ref : refs) {
    if (ref.entity_type != EntityType::Track ||
        ref.library_id != library_id_) {
      Error error = Error::make(ErrorCode::InvalidRequest,
                                "invalid track reference: " + to_string(ref));
      error.library_id = library_id_;
      return R::failure(std::move(error));
    }
  }

  std::vector<TrackBatchItem> out;
  out.reserve(refs.size());
  for (const TrackRef &ref : refs) {
    out.push_back(load_track(ref, ctx));
  }
  return R::success(std::move(out));
}

Result<Track> LocalLibrary::load_track(const TrackRef &ref,
                                       const CallContext &ctx) {
  using R = Result<Track>;
  // 先校验引用，避免非法请求命中缓存。
  if (ref.entity_type != EntityType::Track || ref.library_id != library_id_) {
    return R::failure(
        Error::make(ErrorCode::InvalidRequest, "invalid track reference"));
  }
  if (!internal_id_of(ref)) {
    return R::failure(Error::make(ErrorCode::NotFound, "track not found"));
  }
  const auto cache = metadata_cache_;
  if (cache == nullptr || metadata_ttl_.count() <= 0) {
    return fetch_track(ref, ctx);
  }

  auto self = shared_from_this();
  auto fetch = [self, ref, ctx] { return self->fetch_track(ref, ctx); };
  auto revalidate = [self, ref](RequestCancel &) {
    return self->fetch_track(ref, CallContext{});
  };
  auto cached = cache->get_track(
      MetadataCacheKey{"track", to_string(ref)},
      MetadataCacheConfig(metadata_ttl_), std::move(fetch),
      std::move(revalidate));
  if (!cached.ok()) {
    return R::failure(cached.error());
  }
  return R::success(*cached.value());
}

Result<Track> LocalLibrary::fetch_track(const TrackRef &ref,
                                        const CallContext &) {
  if (ref.entity_type != EntityType::Track || ref.library_id != library_id_) {
    return Result<Track>::failure(
        Error::make(ErrorCode::InvalidRequest, "invalid track reference"));
  }
  const auto internal_id = internal_id_of(ref);
  if (!internal_id) {
    return Result<Track>::failure(
        Error::make(ErrorCode::NotFound, "track not found"));
  }
  repo::TrackRepo tracks(db());
  const auto row = tracks.byId(*internal_id);
  if (!row) {
    return Result<Track>::failure(
        Error::make(ErrorCode::NotFound, "track not found"));
  }
  return Result<Track>::success(build_track(*row));
}

Result<Album> LocalLibrary::get_album(const AlbumRef &ref,
                                      const CallContext &ctx) {
  using R = Result<Album>;
  if (ref.entity_type != EntityType::Album || ref.library_id != library_id_) {
    return R::failure(
        Error::make(ErrorCode::InvalidRequest, "invalid album reference"));
  }
  if (!internal_id_of(ref)) {
    return R::failure(Error::make(ErrorCode::NotFound, "album not found"));
  }
  const auto cache = metadata_cache_;
  if (cache == nullptr || metadata_ttl_.count() <= 0) {
    return fetch_album(ref, ctx);
  }

  auto self = shared_from_this();
  auto fetch = [self, ref, ctx] { return self->fetch_album(ref, ctx); };
  auto revalidate = [self, ref](RequestCancel &) {
    return self->fetch_album(ref, CallContext{});
  };
  auto cached = cache->get_album(
      MetadataCacheKey{"album", to_string(ref)},
      MetadataCacheConfig(metadata_ttl_), std::move(fetch),
      std::move(revalidate));
  if (!cached.ok()) {
    return R::failure(cached.error());
  }
  return R::success(*cached.value());
}

Result<Album> LocalLibrary::fetch_album(const AlbumRef &ref,
                                        const CallContext &) {
  if (ref.entity_type != EntityType::Album || ref.library_id != library_id_) {
    return Result<Album>::failure(
        Error::make(ErrorCode::InvalidRequest, "invalid album reference"));
  }
  const auto internal_id = internal_id_of(ref);
  if (!internal_id) {
    return Result<Album>::failure(
        Error::make(ErrorCode::NotFound, "album not found"));
  }
  repo::AlbumRepo albums(db());
  const auto row = albums.byId(*internal_id);
  if (!row) {
    return Result<Album>::failure(
        Error::make(ErrorCode::NotFound, "album not found"));
  }
  return Result<Album>::success(build_album(*row));
}

Result<Artist> LocalLibrary::get_artist(const ArtistRef &ref,
                                        const CallContext &ctx) {
  using R = Result<Artist>;
  if (ref.entity_type != EntityType::Artist || ref.library_id != library_id_) {
    return R::failure(
        Error::make(ErrorCode::InvalidRequest, "invalid artist reference"));
  }
  if (!internal_id_of(ref)) {
    return R::failure(Error::make(ErrorCode::NotFound, "artist not found"));
  }
  const auto cache = metadata_cache_;
  if (cache == nullptr || metadata_ttl_.count() <= 0) {
    return fetch_artist(ref, ctx);
  }

  auto self = shared_from_this();
  auto fetch = [self, ref, ctx] { return self->fetch_artist(ref, ctx); };
  auto revalidate = [self, ref](RequestCancel &) {
    return self->fetch_artist(ref, CallContext{});
  };
  auto cached = cache->get_artist(
      MetadataCacheKey{"artist", to_string(ref)},
      MetadataCacheConfig(metadata_ttl_), std::move(fetch),
      std::move(revalidate));
  if (!cached.ok()) {
    return R::failure(cached.error());
  }
  return R::success(*cached.value());
}

Result<Artist> LocalLibrary::fetch_artist(const ArtistRef &ref,
                                          const CallContext &) {
  if (ref.entity_type != EntityType::Artist || ref.library_id != library_id_) {
    return Result<Artist>::failure(
        Error::make(ErrorCode::InvalidRequest, "invalid artist reference"));
  }
  const auto internal_id = internal_id_of(ref);
  if (!internal_id) {
    return Result<Artist>::failure(
        Error::make(ErrorCode::NotFound, "artist not found"));
  }
  repo::ArtistRepo artists(db());
  const auto row = artists.byId(*internal_id);
  if (!row) {
    return Result<Artist>::failure(
        Error::make(ErrorCode::NotFound, "artist not found"));
  }
  return Result<Artist>::success(build_artist(*row));
}

Result<Page<Track>> LocalLibrary::list_album_tracks(const AlbumRef &ref,
                                                    const PageRequest &page,
                                                    const CallContext &) {
  if (ref.entity_type != EntityType::Album || ref.library_id != library_id_) {
    return Result<Page<Track>>::failure(
        Error::make(ErrorCode::InvalidRequest, "invalid album reference"));
  }
  const auto internal_id = internal_id_of(ref);
  if (!internal_id) {
    return Result<Page<Track>>::failure(
        Error::make(ErrorCode::NotFound, "album not found"));
  }
  repo::TrackRepo tracks(db());
  std::vector<repo::Track> rows = tracks.byAlbum(*internal_id);
  Page<Track> out;
  const int limit = page.limit > 0 ? page.limit : 50;
  const std::size_t total = rows.size();
  const std::size_t take =
      std::min<std::size_t>(total, static_cast<std::size_t>(limit));
  rows.resize(take);

  // 详情页一次取整张专辑：曲目行已由 byAlbum 取回，其余关联数据由
  // build_tracks 按 id 集合批量查，避免每首曲目再发多条 SQL（远端
  // PostgreSQL 下 15 首就是 100+ 次往返）。
  out.items = build_tracks(rows);
  out.has_more = total > out.items.size();
  return Result<Page<Track>>::success(std::move(out));
}

Result<Page<Album>> LocalLibrary::list_artist_albums(const ArtistRef &ref,
                                                     const PageRequest &page,
                                                     const CallContext &) {
  if (ref.entity_type != EntityType::Artist || ref.library_id != library_id_) {
    return Result<Page<Album>>::failure(
        Error::make(ErrorCode::InvalidRequest, "invalid artist reference"));
  }
  const auto internal_id = internal_id_of(ref);
  if (!internal_id) {
    return Result<Page<Album>>::failure(
        Error::make(ErrorCode::NotFound, "artist not found"));
  }
  repo::AlbumRepo albums(db());
  std::vector<repo::Album> rows = albums.byArtist(*internal_id);
  Page<Album> out;
  const int limit = page.limit > 0 ? page.limit : 50;
  const std::size_t total = rows.size();
  const std::size_t take =
      std::min<std::size_t>(total, static_cast<std::size_t>(limit));
  rows.resize(take);

  // 专辑行已带 artist_ids 聚合列，这里只批量补艺术家名。
  out.items = build_albums(rows);
  out.has_more = total > out.items.size();
  return Result<Page<Album>>::success(std::move(out));
}

Result<Page<SearchHit>> LocalLibrary::search(const SearchQuery &query,
                                             const CallContext &) {
  // types 决定出哪些实体：客户端「专辑」页要 Album，不能再拿曲目顶替
  // （否则卡片是 Audio，点进去按专辑取子项必然为空）。
  const bool all_types = query.types.empty();
  const auto wants = [&query, all_types](EntityType type) {
    return all_types || std::find(query.types.begin(), query.types.end(),
                                  type) != query.types.end();
  };
  const bool want_tracks = wants(EntityType::Track);
  const bool want_albums = wants(EntityType::Album);
  const bool want_artists =
      wants(EntityType::Artist) || wants(EntityType::AlbumArtist);

  Page<SearchHit> page;
  if (query.text.empty() || (!want_tracks && !want_albums && !want_artists)) {
    return Result<Page<SearchHit>>::success(std::move(page));
  }

  const int limit = query.page.limit > 0 ? query.page.limit : 50;
  // 三类命中按「专辑 -> 艺术家 -> 曲目」的固定顺序拼成一条结果流，所以
  // 每类各取到 offset + limit + 1 条就够切片；窗口设上限，避免深偏移把
  // 一次请求放大成整表扫描。
  constexpr int kMaxWindow = 2000;
  const int offset = search_offset(query.page.cursor);
  if (offset >= kMaxWindow) {
    return Result<Page<SearchHit>>::success(std::move(page));
  }
  const int want = std::min(offset + limit + 1, kMaxWindow);
  std::vector<SearchHit> hits;

  if (want_albums) {
    repo::AlbumRepo albums(db());
    for (Album &album : build_albums(albums.search(query.text, want))) {
      SearchHit hit;
      hit.kind = EntityType::Album;
      hit.ref = album.ref;
      hit.title = album.title;
      hit.album_artists = album.artists;
      if (!album.artists.empty()) {
        hit.subtitle = album.artists.front().name;
      }
      hit.artwork = album.artwork;
      hits.push_back(std::move(hit));
    }
  }

  if (want_artists) {
    repo::ArtistRepo artists(db());
    for (Artist &artist : build_artists(artists.search(query.text, want))) {
      SearchHit hit;
      hit.kind = EntityType::Artist;
      hit.ref = artist.ref;
      hit.title = artist.name;
      hit.artwork = artist.artwork;
      hits.push_back(std::move(hit));
    }
  }

  if (want_tracks) {
    repo::TrackRepo track_repo(db());
    std::vector<Track> tracks =
        build_tracks(track_repo.search(query.text, want));
    for (Track &track : tracks) {
      if (!query.artists.empty()) {
        const bool match =
            std::any_of(query.artists.begin(), query.artists.end(),
                        [&](const std::string &name) {
                          return contains_name(track.artists, name);
                        });
        if (!match) {
          continue;
        }
      }
      if (!query.album_artists.empty()) {
        const bool match =
            std::any_of(query.album_artists.begin(), query.album_artists.end(),
                        [&](const std::string &name) {
                          return contains_name(track.album_artists, name);
                        });
        if (!match) {
          continue;
        }
      }

      SearchHit hit;
      hit.kind = EntityType::Track;
      hit.ref = track.ref;
      hit.title = track.title;
      hit.artists = track.artists;
      hit.album_artists = track.album_artists;
      hit.album = track.album;
      hit.artwork = track.artwork;
      hit.duration_ms = track.duration_ms;
      hit.playable = track.playable;
      if (!track.artists.empty()) {
        hit.subtitle = track.artists.front().name;
      }
      hits.push_back(std::move(hit));
    }
  }

  const int total = static_cast<int>(hits.size());
  const int start = std::min(offset, total);
  const int take = std::min(limit, total - start);
  page.items.reserve(static_cast<std::size_t>(take));
  for (int i = 0; i < take; ++i) {
    page.items.push_back(std::move(hits[static_cast<std::size_t>(start + i)]));
  }
  page.has_more = total > start + take;
  if (page.has_more) {
    page.next_cursor = std::to_string(start + take);
  }
  return Result<Page<SearchHit>>::success(std::move(page));
}

Result<ResolvedStream>
LocalLibrary::resolve_playback(const TrackRef &ref, StreamIntent intent,
                               const CallContext &ctx) {
  using R = Result<ResolvedStream>;
  if (ref.entity_type != EntityType::Track || ref.library_id != library_id_) {
    return R::failure(
        Error::make(ErrorCode::InvalidRequest, "invalid track reference"));
  }
  const auto internal_id = internal_id_of(ref);
  if (!internal_id) {
    return R::failure(Error::make(ErrorCode::NotFound, "track not found"));
  }
  repo::TrackRepo tracks(db());
  const auto row = tracks.byId(*internal_id);
  if (!row) {
    return R::failure(Error::make(ErrorCode::NotFound, "track not found"));
  }
  if (row->entity_id.empty()) {
    return R::failure(
        Error::make(ErrorCode::NotFound, "track has no entity id"));
  }

  StreamMetadata metadata;
  metadata.owner = ref;
  metadata.mime_type = mime_for(row->format);
  metadata.size_bytes = row->size_bytes > 0 ? row->size_bytes : -1;
  metadata.seekable = true;

  if (intent == StreamIntent::MetadataOnly) {
    return R::success(ResolvedStream{std::move(metadata), nullptr});
  }

  if (storage_ == nullptr) {
    return R::failure(Error::make(
        ErrorCode::ProviderUnavailable, "storage service is not configured"));
  }
  auto opened = storage_->open(row->entity_id,
                               storage::OpenOptions{ctx.cancel});
  if (!opened.ok()) {
    return R::failure(opened.error());
  }
  std::unique_ptr<musicd::io::IByteReader> stream = std::move(opened).value();
  if (stream == nullptr) {
    return R::failure(
        Error::make(ErrorCode::Internal, "storage returned no stream"));
  }
  auto *meta = musicd::io::as_stream_metadata(stream.get());
  if (meta == nullptr) {
    std::cerr << "local stream lacks metadata capability" << std::endl;
    return R::failure(Error::make(ErrorCode::Internal,
                                  "stream lacks metadata capability"));
  }
  const auto ready = meta->prepare();
  if (!ready.ok()) {
    return R::failure(ready.error());
  }
  const musicd::io::StreamInfo info = meta->info();
  if (info.size_bytes > 0) {
    metadata.size_bytes = info.size_bytes;
  }
  if (!info.mime_type.empty()) {
    metadata.mime_type = info.mime_type;
  }
  return R::success(
      ResolvedStream{std::move(metadata), std::move(stream)});
}

Result<Lyrics> LocalLibrary::get_lyrics(const TrackRef &ref,
                                        const CallContext &) {
  if (ref.entity_type != EntityType::Track || ref.library_id != library_id_) {
    return Result<Lyrics>::failure(
        Error::make(ErrorCode::InvalidRequest, "invalid track reference"));
  }
  const auto internal_id = internal_id_of(ref);
  if (!internal_id) {
    return Result<Lyrics>::failure(
        Error::make(ErrorCode::NotFound, "track not found"));
  }

  std::string text;
  {
    const auto result = db().query(schema::sql::kTrackLyricsByTrackId,
                                   {static_cast<std::int64_t>(*internal_id)});
    if (result.rows.empty()) {
      return Result<Lyrics>::failure(
          Error::make(ErrorCode::NotFound, "lyrics not found"));
    }
    text = text_at(result.rows.front(), 0);
  }
  if (text.empty()) {
    return Result<Lyrics>::failure(
        Error::make(ErrorCode::NotFound, "lyrics not found"));
  }

  // 解析统一在媒体库层完成（与远端同一份实现）。
  Lyrics lyrics = parse_plain_lyrics(ref, text);
  return Result<Lyrics>::success(std::move(lyrics));
}

LocalLibrary::CoverSource
LocalLibrary::cover_source_of(const SourceRef &owner) const {
  const auto internal_id = internal_id_of(owner);
  if (!internal_id) {
    return {};
  }

  if (owner.entity_type == EntityType::Album) {
    const auto result =
        db().query("SELECT entity_id FROM album WHERE id = ?",
                   {static_cast<std::int64_t>(*internal_id)});
    if (!result.rows.empty()) {
      return {text_at(result.rows.front(), 0)};
    }
    return {};
  }

  if (owner.entity_type == EntityType::Track) {
    const auto result =
        db().query("SELECT al.entity_id FROM track t "
                   "JOIN album al ON al.id = t.album_id WHERE t.id = ?",
                   {static_cast<std::int64_t>(*internal_id)});
    if (!result.rows.empty()) {
      return {text_at(result.rows.front(), 0)};
    }
    return {};
  }

  if (owner.entity_type == EntityType::Artist ||
      owner.entity_type == EntityType::AlbumArtist) {
    const auto result = db().query(
        "SELECT al.entity_id FROM album al JOIN album_artist aa "
        "ON aa.album_id = al.id WHERE aa.artist_id = ? AND "
        "al.entity_id IS NOT NULL AND al.entity_id <> '' "
        "ORDER BY al.id LIMIT 1",
        {static_cast<std::int64_t>(*internal_id)});
    if (!result.rows.empty()) {
      return {text_at(result.rows.front(), 0)};
    }
  }
  return {};
}

std::optional<std::string>
LocalLibrary::artwork_entity_id(const SourceRef &owner) const {
  const CoverSource cover = cover_source_of(owner);
  if (cover.entity_id.empty()) {
    return std::nullopt;
  }
  return cover.entity_id;
}

Result<ArtworkRef> LocalLibrary::get_artwork(const SourceRef &owner,
                                             const CallContext &) {
  const CoverSource cover = cover_source_of(owner);
  if (cover.entity_id.empty()) {
    return Result<ArtworkRef>::failure(
        Error::make(ErrorCode::NotFound, "artwork not found"));
  }
  ArtworkRef artwork;
  artwork.owner = owner;
  artwork.kind = "primary";
  return Result<ArtworkRef>::success(std::move(artwork));
}

Result<ResolvedStream>
LocalLibrary::artwork_location(const ArtworkRef &ref, StreamIntent intent,
                               const CallContext &ctx) {
  using R = Result<ResolvedStream>;
  const CoverSource cover = cover_source_of(ref.owner);
  if (cover.entity_id.empty()) {
    return R::failure(Error::make(ErrorCode::NotFound, "artwork not found"));
  }

  const std::string mime = "image/jpeg";
  StreamMetadata metadata;
  metadata.owner = ref.owner;
  metadata.mime_type = mime;
  metadata.size_bytes = -1;
  metadata.seekable = true;

  // MetadataOnly 不打开缓存，也不建立上游连接。
  if (intent == StreamIntent::MetadataOnly) {
    return R::success(ResolvedStream{std::move(metadata), nullptr});
  }

  if (storage_ == nullptr) {
    return R::failure(Error::make(
        ErrorCode::ProviderUnavailable, "storage service is not configured"));
  }

  const std::string entity_id = cover.entity_id;
  std::shared_ptr<storage::IStorageReader> storage = storage_;
  auto source_factory = [storage, entity_id,
                         cancel = ctx.cancel]()
      -> Result<std::unique_ptr<musicd::io::IByteReader>> {
    return storage->open(entity_id, storage::OpenOptions{cancel});
  };

  std::unique_ptr<musicd::io::IByteReader> stream;
  std::shared_ptr<CacheLibrary> cache = cache_library_;
  if (cache != nullptr && cache->enabled()) {
    // 本地库不做缩放：尺寸不改变字节，生成缓存身份前清掉，避免同一张
    // 原图因不同尺寸多存多行 descriptor。
    ArtworkRef cache_ref = ref;
    cache_ref.width.reset();
    cache_ref.height.reset();
    const ImageCacheDescriptor descriptor =
        image_cache_descriptor_for(cache_ref);
    auto opened = cache->open(descriptor, source_factory, mime);
    if (opened.ok()) {
      stream = std::move(opened).value();
    } else {
      // 缓存层失败不能影响出图：回退到源流。
      auto direct = source_factory();
      if (!direct.ok()) {
        return R::failure(direct.error());
      }
      stream = std::move(direct).value();
    }
  } else {
    auto direct = source_factory();
    if (!direct.ok()) {
      return R::failure(direct.error());
    }
    stream = std::move(direct).value();
  }

  if (stream == nullptr) {
    return R::failure(
        Error::make(ErrorCode::Internal, "artwork stream is not available"));
  }
  auto *meta = musicd::io::as_stream_metadata(stream.get());
  if (meta == nullptr) {
    std::cerr << "local artwork stream lacks metadata capability" << std::endl;
    return R::failure(Error::make(ErrorCode::Internal,
                                  "stream lacks metadata capability"));
  }
  const auto ready = meta->prepare();
  if (!ready.ok()) {
    return R::failure(ready.error());
  }
  const musicd::io::StreamInfo info = meta->info();
  if (!info.mime_type.empty()) {
    metadata.mime_type = info.mime_type;
  }
  if (info.size_bytes >= 0) {
    metadata.size_bytes = info.size_bytes;
  }
  metadata.seekable = info.seekable;
  // 没有本地实体文件时，版本号只能来自存储服务的响应头（ETag/Content-MD5/
  // Last-Modified）；命中缓存时由缓存条目回放当初提交的同一个值。
  if (!metadata.etag.has_value() && info.etag.has_value()) {
    metadata.etag = info.etag;
  }
  return R::success(
      ResolvedStream{std::move(metadata), std::move(stream)});
}

CatalogSnapshot LocalLibrary::snapshot() {
  CatalogSnapshot out;

  std::unordered_map<int, std::string> artist_names;
  {
    const auto result = db().query("SELECT id, name FROM artist");
    for (const auto &row : result.rows) {
      artist_names.emplace(static_cast<int>(int_at(row, 0)), text_at(row, 1));
    }
  }

  std::unordered_map<int, std::vector<int>> album_artist_ids;
  {
    const auto result =
        db().query("SELECT album_id, artist_id FROM album_artist ORDER BY "
                   "album_id, position");
    for (const auto &row : result.rows) {
      album_artist_ids[static_cast<int>(int_at(row, 0))].push_back(
          static_cast<int>(int_at(row, 1)));
    }
  }

  std::unordered_map<int, std::vector<int>> track_artist_ids;
  {
    const auto result =
        db().query("SELECT track_id, artist_id FROM track_artist ORDER BY "
                   "track_id, position");
    for (const auto &row : result.rows) {
      track_artist_ids[static_cast<int>(int_at(row, 0))].push_back(
          static_cast<int>(int_at(row, 1)));
    }
  }

  std::unordered_map<int, std::vector<GenreEntry>> genre_by_track;
  std::unordered_set<std::string> seen_genres;
  {
    const auto result =
        db().query("SELECT tg.track_id, g.id, g.name FROM track_genre tg "
                   "JOIN genre g ON g.id = tg.genre_id ORDER BY g.name");
    for (const auto &row : result.rows) {
      const GenreEntry entry{static_cast<int>(int_at(row, 1)), text_at(row, 2)};
      genre_by_track[static_cast<int>(int_at(row, 0))].push_back(entry);
      if (seen_genres.insert(entry.name).second) {
        out.genres.push_back(entry);
      }
    }
  }

  std::unordered_map<int, long long> album_duration;
  std::unordered_map<int, int> album_count;
  std::unordered_map<int, std::size_t> album_index_by_internal;
  std::unordered_set<int> album_cover_tag;
  {
    const auto result = db().query(
        "SELECT album_id, COUNT(*), COALESCE(SUM(duration_ms), 0) FROM track "
        "WHERE album_id > 0 GROUP BY album_id");
    for (const auto &row : result.rows) {
      const int album_id = static_cast<int>(int_at(row, 0));
      album_count[album_id] = static_cast<int>(int_at(row, 1));
      album_duration[album_id] = int_at(row, 2);
    }
  }

  std::unordered_set<int> lyrics_tracks;
  {
    const auto result =
        db().query("SELECT track_id FROM track_lyrics WHERE text <> ''");
    for (const auto &row : result.rows) {
      lyrics_tracks.insert(static_cast<int>(int_at(row, 0)));
    }
  }

  {
    const auto result = db().query(
        "SELECT a.id, a.name, a.year, a.entity_id FROM album a ORDER BY a.name");
    for (const auto &source : result.rows) {
      repo::Album row;
      row.id = static_cast<int>(int_at(source, 0));
      row.name = text_at(source, 1);
      row.year = static_cast<int>(int_at(source, 2));
      row.entity_id =
          is_null_at(source, 3) ? std::string() : text_at(source, 3);
      const auto it = album_artist_ids.find(row.id);
      if (it != album_artist_ids.end()) {
        row.artist_ids = it->second;
      }

      Album album;
      album.ref = ref_for(EntityType::Album, row.id);
      album.title = row.name;
      album.year = row.year > 0 ? std::optional<int>(row.year) : std::nullopt;
      for (const int artist_id : row.artist_ids) {
        const auto name = artist_names.find(artist_id);
        if (name == artist_names.end()) {
          continue;
        }
        album.artists.push_back(AlbumArtistLink{
            ref_for(EntityType::AlbumArtist, artist_id), name->second});
      }
      if (!row.entity_id.empty()) {
        album.artwork = ArtworkRef{ref_for(EntityType::Album, row.id),
                                   "primary"};
        album_cover_tag.insert(row.id);
      }
      out.album_track_count[row.id] = album_count[row.id];
      out.album_duration_ms[row.id] = album_duration[row.id];
      out.artist_album_count[row.id] = 0;
      album_index_by_internal[row.id] = out.albums.size();
      out.album_internal_ids.push_back(row.id);
      out.albums.push_back(std::move(album));
    }
  }

  {
    const auto result =
        db().query("SELECT id, name, sort_name FROM artist ORDER BY "
                   "COALESCE(NULLIF(sort_name, ''), name)");
    for (const auto &row : result.rows) {
      Artist artist;
      artist.ref =
          ref_for(EntityType::Artist, static_cast<int>(int_at(row, 0)));
      artist.name = text_at(row, 1);
      artist.sort_name = is_null_at(row, 2) ? std::string() : text_at(row, 2);
      out.artist_internal_ids.push_back(static_cast<int>(int_at(row, 0)));
      out.artists.push_back(std::move(artist));
    }
  }

  for (const auto &kv : album_artist_ids) {
    for (const int artist_id : kv.second) {
      out.artist_album_count[artist_id] += 1;
    }
  }

  {
    const auto result = db().query(
        "SELECT id, root_id, path, title, album_id, disc_no, track_no, "
        "duration_ms, bitrate, sample_rate, channels, format, size_bytes, "
        "mtime, "
        "added_at, play_count, last_played, rating FROM track "
        "ORDER BY album_id, disc_no, track_no, id");
    for (const auto &source : result.rows) {
      repo::Track row;
      row.id = static_cast<int>(int_at(source, 0));
      row.root_id = static_cast<int>(int_at(source, 1));
      row.path = is_null_at(source, 2) ? std::string() : text_at(source, 2);
      row.title = is_null_at(source, 3) ? std::string() : text_at(source, 3);
      row.album_id = static_cast<int>(int_at(source, 4));
      row.disc_no = static_cast<int>(int_at(source, 5));
      row.track_no = static_cast<int>(int_at(source, 6));
      row.duration_ms = static_cast<int>(int_at(source, 7));
      row.bitrate = static_cast<int>(int_at(source, 8));
      row.sample_rate = static_cast<int>(int_at(source, 9));
      row.channels = static_cast<int>(int_at(source, 10));
      row.format = is_null_at(source, 11) ? std::string() : text_at(source, 11);
      row.size_bytes = int_at(source, 12);
      row.mtime = int_at(source, 13);
      row.added_at =
          is_null_at(source, 14) ? std::string() : text_at(source, 14);
      row.play_count = static_cast<int>(int_at(source, 15));
      row.last_played =
          is_null_at(source, 16) ? std::string() : text_at(source, 16);
      row.rating = static_cast<int>(int_at(source, 17));

      const auto tracks_it = track_artist_ids.find(row.id);
      if (tracks_it != track_artist_ids.end()) {
        row.artist_ids = tracks_it->second;
      }

      Track track;
      track.ref = ref_for(EntityType::Track, row.id);
      track.title = row.title;
      track.duration_ms = row.duration_ms > 0
                              ? std::optional<long long>(row.duration_ms)
                              : std::nullopt;
      track.track_no =
          row.track_no > 0 ? std::optional<int>(row.track_no) : std::nullopt;
      track.disc_no =
          row.disc_no > 0 ? std::optional<int>(row.disc_no) : std::nullopt;
      track.user_data.play_count = row.play_count;
      track.user_data.last_played = row.last_played;
      track.user_data.rating = row.rating;
      track.user_data.added_at = row.added_at;
      track.audio.bitrate_kbps =
          row.bitrate > 0 ? std::optional<int>(row.bitrate) : std::nullopt;
      track.audio.sample_rate = row.sample_rate > 0
                                    ? std::optional<int>(row.sample_rate)
                                    : std::nullopt;
      track.audio.channels =
          row.channels > 0 ? std::optional<int>(row.channels) : std::nullopt;
      track.audio.format = row.format;
      track.audio.size_bytes = row.size_bytes > 0
                                   ? std::optional<long long>(row.size_bytes)
                                   : std::nullopt;

      for (const int artist_id : row.artist_ids) {
        const auto name = artist_names.find(artist_id);
        if (name == artist_names.end()) {
          continue;
        }
        track.artists.push_back(
            ArtistLink{ref_for(EntityType::Artist, artist_id), name->second});
      }

      if (row.album_id > 0) {
        const auto album_it = album_artist_ids.find(row.album_id);
        const auto album_pos = album_index_by_internal.find(row.album_id);
        if (album_pos != album_index_by_internal.end()) {
          const Album &album = out.albums[album_pos->second];
          track.album = AlbumLink{album.ref, album.title};
          track.year = album.year;
        }
        if (album_it != album_artist_ids.end()) {
          for (const int artist_id : album_it->second) {
            const auto name = artist_names.find(artist_id);
            if (name == artist_names.end()) {
              continue;
            }
            track.album_artists.push_back(AlbumArtistLink{
                ref_for(EntityType::AlbumArtist, artist_id), name->second});
          }
        }
        if (album_cover_tag.count(row.album_id) != 0) {
          track.artwork = ArtworkRef{ref_for(EntityType::Album, row.album_id),
                                     "primary"};
        }
      }

      const auto genres_it = genre_by_track.find(row.id);
      if (genres_it != genre_by_track.end()) {
        for (const auto &genre : genres_it->second) {
          track.genres.push_back(genre.name);
        }
        out.track_genres[row.id] = genres_it->second;
      }

      track.lyrics_available = lyrics_tracks.count(row.id) != 0;
      out.track_paths[row.id] = row.path;
      out.track_internal_ids.push_back(row.id);
      out.tracks.push_back(std::move(track));
    }
  }

  {
    const auto result = db().query(
        "SELECT t.id FROM track t JOIN play_event pe ON t.id = pe.track_id "
        "ORDER BY pe.played_at DESC");
    for (const auto &row : result.rows) {
      out.recent_play_track_ids.push_back(static_cast<int>(int_at(row, 0)));
    }
  }

  return out;
}

std::optional<TrackTransport>
LocalLibrary::track_transport(int internal_id) const {
  TrackTransport transport;
  {
    const auto result =
        db().query("SELECT path, mtime, album_id FROM track WHERE id = ?",
                   {static_cast<std::int64_t>(internal_id)});
    if (!result.rows.empty()) {
      const auto &row = result.rows.front();
      transport.path = is_null_at(row, 0) ? std::string() : text_at(row, 0);
      transport.mtime = int_at(row, 1);
      transport.album_internal_id = static_cast<int>(int_at(row, 2));
    } else {
      return std::nullopt;
    }
  }
  {
    const auto result =
        db().query("SELECT artist_id FROM track_artist WHERE track_id = ? "
                   "ORDER BY position",
                   {static_cast<std::int64_t>(internal_id)});
    for (const auto &row : result.rows) {
      transport.artist_internal_ids.push_back(static_cast<int>(int_at(row, 0)));
    }
  }
  return transport;
}

// ---------------------------------------------------------------------------
// CatalogLister：门面的聚合列表只经由本接口取全量条目，不再遍历库。
// 实现走本地快照（一次读全，内部再用 SQL 的收益远小于一致性成本）。
// ---------------------------------------------------------------------------

namespace {

std::int64_t local_offset_of(const std::optional<std::string> &cursor) {
  if (!cursor.has_value() || cursor->empty()) {
    return 0;
  }
  try {
    const long long parsed = std::stoll(*cursor);
    return parsed > 0 ? static_cast<std::int64_t>(parsed) : 0;
  } catch (const std::exception &) {
    return 0;
  }
}

template <typename T>
Page<T> local_slice_page(const std::vector<T> &all, const PageRequest &page) {
  const std::int64_t total = static_cast<std::int64_t>(all.size());
  const std::int64_t offset = std::min(local_offset_of(page.cursor), total);
  std::int64_t end = total;
  if (page.limit > 0) {
    end = std::min(total, offset + static_cast<std::int64_t>(page.limit));
  }
  Page<T> out;
  out.items.reserve(static_cast<std::size_t>(end - offset));
  for (std::int64_t i = offset; i < end; ++i) {
    out.items.push_back(all[static_cast<std::size_t>(i)]);
  }
  if (end < total) {
    out.has_more = true;
    out.next_cursor = std::to_string(end);
  }
  return out;
}

} // namespace

Result<Page<Track>> LocalLibrary::list_tracks(const PageRequest &page,
                                              const CallContext &) {
  const CatalogSnapshot snap = snapshot();
  return Result<Page<Track>>::success(local_slice_page(snap.tracks, page));
}

Result<Page<Album>> LocalLibrary::list_albums(const PageRequest &page,
                                              const CallContext &) {
  const CatalogSnapshot snap = snapshot();
  return Result<Page<Album>>::success(local_slice_page(snap.albums, page));
}

Result<Page<Artist>> LocalLibrary::list_artists(const PageRequest &page,
                                                const CallContext &) {
  const CatalogSnapshot snap = snapshot();
  return Result<Page<Artist>>::success(local_slice_page(snap.artists, page));
}

Result<Page<Track>> LocalLibrary::list_recent(const PageRequest &page,
                                              const CallContext &) {
  CatalogSnapshot snap = snapshot();
  std::stable_sort(snap.tracks.begin(), snap.tracks.end(),
                   [](const Track &a, const Track &b) {
                     return a.user_data.added_at > b.user_data.added_at;
                   });
  return Result<Page<Track>>::success(local_slice_page(snap.tracks, page));
}

db::Session &LocalLibrary::db() const { return session_provider_(); }

// ---------------------------------------------------------------------------
// LibraryWriter
// ---------------------------------------------------------------------------

Error LocalLibrary::make_error(ErrorCode code, std::string message) const {
  return make_ref_error(library_id_, code, std::move(message));
}

Error LocalLibrary::map_db_error(const db::Error &error,
                                 const char *context) const {
  ErrorCode code = ErrorCode::Internal;
  switch (error.kind()) {
  case db::ErrorKind::Constraint:
  case db::ErrorKind::NotNull:
    code = ErrorCode::Conflict;
    break;
  case db::ErrorKind::Busy:
  case db::ErrorKind::Unavailable:
    code = ErrorCode::ProviderUnavailable;
    break;
  case db::ErrorKind::Timeout:
    code = ErrorCode::Timeout;
    break;
  case db::ErrorKind::Auth:
    code = ErrorCode::PermissionDenied;
    break;
  case db::ErrorKind::Unsupported:
    code = ErrorCode::Unsupported;
    break;
  case db::ErrorKind::Internal:
    code = ErrorCode::Internal;
    break;
  }
  Error out = make_error(code, std::string(context) + ": " + error.what());
  out.retryable = code == ErrorCode::ProviderUnavailable ||
                  code == ErrorCode::Timeout;
  return out;
}

int LocalLibrary::ensure_writer_root() {
  repo::ScanRootRepo roots(db());
  const int id = roots.add(kWriterRootPath, "", "", kWriterRootName,
                           kWriterRootType);
  if (id <= 0) {
    throw db::Error(db::ErrorKind::Internal, "writer scan root was not created");
  }
  return id;
}

std::string
LocalLibrary::writer_artist_key(const std::vector<int> &artist_ids) const {
  repo::ArtistRepo artists(db());
  std::vector<std::string> sorted;
  sorted.reserve(artist_ids.size());
  for (const int id : artist_ids) {
    const auto artist = artists.byId(id);
    if (!artist) {
      continue;
    }
    std::string lowered = lower(artist->name);
    if (!lowered.empty()) {
      sorted.push_back(std::move(lowered));
    }
  }
  std::sort(sorted.begin(), sorted.end());
  sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
  std::string key;
  for (std::size_t i = 0; i < sorted.size(); ++i) {
    if (i != 0) {
      key.push_back('|');
    }
    key += sorted[i];
  }
  return key;
}

void LocalLibrary::invalidate_entity(const char *ns,
                                     const SourceRef &ref) {
  if (metadata_cache_ == nullptr) {
    return;
  }
  metadata_cache_->invalidate(MetadataCacheKey{ns, to_string(ref)});
}

void LocalLibrary::invalidate_track(int id) {
  invalidate_entity("track", ref_for(EntityType::Track, id));
}

void LocalLibrary::invalidate_album(int id) {
  invalidate_entity("album", ref_for(EntityType::Album, id));
}

void LocalLibrary::invalidate_artist(int id) {
  invalidate_entity("artist", ref_for(EntityType::Artist, id));
}

Result<std::vector<Track>>
LocalLibrary::create_tracks(const std::vector<TrackCreate> &inputs,
                            const CallContext &) {
  using R = Result<std::vector<Track>>;
  if (inputs.empty()) {
    return R::success({});
  }
  for (const TrackCreate &input : inputs) {
    if (!has_text(input.title)) {
      return R::failure(make_error(ErrorCode::InvalidRequest,
                                   "track title must not be empty"));
    }
    if (!storage::valid_entity_id(trim_copy(input.storage_entity_id))) {
      return R::failure(make_error(ErrorCode::InvalidRequest,
                                   "track storage_entity_id must be a UUID"));
    }
    if (input.track_no.has_value() && *input.track_no < 0) {
      return R::failure(make_error(ErrorCode::InvalidRequest,
                                   "track_no must be non-negative"));
    }
    if (input.disc_no.has_value() && *input.disc_no <= 0) {
      return R::failure(make_error(ErrorCode::InvalidRequest,
                                   "disc_no must be positive"));
    }
    std::unordered_set<int> seen_artists;
    for (const ArtistRef &artist : input.artists) {
      const auto id =
          checked_ref_id(*this, library_id_, artist, EntityType::Artist,
                         "artist");
      if (!id.ok()) {
        return R::failure(id.error());
      }
      if (!seen_artists.insert(id.value()).second) {
        return R::failure(make_error(ErrorCode::InvalidRequest,
                                     "duplicate artist reference in track"));
      }
    }
    if (input.album) {
      const auto id = checked_ref_id(*this, library_id_, *input.album,
                                     EntityType::Album, "album");
      if (!id.ok()) {
        return R::failure(id.error());
      }
    }
  }

  std::unordered_set<std::string> seen_storage;
  for (const TrackCreate &input : inputs) {
    const std::string id = trim_copy(input.storage_entity_id);
    if (!seen_storage.insert(id).second) {
      return R::failure(
          make_error(ErrorCode::Conflict, "duplicate storage_entity_id"));
    }
  }

  std::vector<int> created_ids;
  try {
    db::Transaction txn(db(), db::TransactionMode::Immediate);
    const int root_id = ensure_writer_root();
    repo::ArtistRepo artists(db());
    repo::AlbumRepo albums(db());
    for (const TrackCreate &input : inputs) {
      const std::string storage_id = trim_copy(input.storage_entity_id);
      if (!db().query(schema::sql::kTrackByEntityId, {storage_id}).rows.empty()) {
        return R::failure(
            make_error(ErrorCode::Conflict, "storage_entity_id already in use"));
      }
      int album_id = 0;
      if (input.album) {
        const auto id = internal_id_of(*input.album);
        if (!id || !albums.byId(*id)) {
          return R::failure(
              make_error(ErrorCode::NotFound, "album not found"));
        }
        album_id = *id;
      }
      for (const ArtistRef &artist : input.artists) {
        const auto id = internal_id_of(artist);
        if (!id || !artists.byId(*id)) {
          return R::failure(
              make_error(ErrorCode::NotFound, "artist not found"));
        }
      }
      const std::string path =
          std::string(kWriterRootName) + "/" + storage_id;
      const int disc_no = input.disc_no.value_or(1);
      const db::Value track_no = nullable_int(input.track_no);
      db().execute(schema::sql::trackInsertWithEntity(db().dialect()),
                   {static_cast<std::int64_t>(root_id), path, input.title,
                    album_id > 0 ? db::Value{static_cast<std::int64_t>(album_id)}
                                 : db::Value{db::Null{}},
                    static_cast<std::int64_t>(disc_no), track_no,
                    static_cast<std::int64_t>(0),
                    static_cast<std::int64_t>(0),
                    static_cast<std::int64_t>(0),
                    static_cast<std::int64_t>(0), std::string(),
                    static_cast<std::int64_t>(0),
                    static_cast<std::int64_t>(0), storage_id});
      const int track_id = static_cast<int>(db().lastInsertId());
      for (std::size_t i = 0; i < input.artists.size(); ++i) {
        const int artist_id = *internal_id_of(input.artists[i]);
        db().execute(schema::sql::kTrackArtistInsertStrict,
                     {static_cast<std::int64_t>(track_id),
                      static_cast<std::int64_t>(artist_id),
                      static_cast<std::int64_t>(i)});
      }
      created_ids.push_back(track_id);
    }
    txn.commit();
  } catch (const db::Error &error) {
    return R::failure(map_db_error(error, "create tracks"));
  } catch (const std::exception &error) {
    return R::failure(
        make_error(ErrorCode::Internal, std::string("create tracks: ") +
                                            error.what()));
  }

  try {
    repo::TrackRepo tracks(db());
    std::vector<repo::Track> rows;
    rows.reserve(created_ids.size());
    for (const int id : created_ids) {
      const auto row = tracks.byId(id);
      if (!row) {
        return R::failure(
            make_error(ErrorCode::Internal, "created track disappeared"));
      }
      rows.push_back(*row);
    }
    return R::success(build_tracks(rows));
  } catch (const db::Error &error) {
    return R::failure(map_db_error(error, "read created tracks"));
  } catch (const std::exception &error) {
    return R::failure(
        make_error(ErrorCode::Internal, std::string("read created tracks: ") +
                                            error.what()));
  }
}

Result<std::vector<Track>>
LocalLibrary::update_tracks(const std::vector<TrackUpdate> &inputs,
                            const CallContext &) {
  using R = Result<std::vector<Track>>;
  if (inputs.empty()) {
    return R::success({});
  }
  std::unordered_set<int> seen;
  for (const TrackUpdate &input : inputs) {
    const auto id =
        checked_ref_id(*this, library_id_, input.ref, EntityType::Track,
                       "track");
    if (!id.ok()) {
      return R::failure(id.error());
    }
    if (!seen.insert(id.value()).second) {
      return R::failure(
          make_error(ErrorCode::InvalidRequest, "duplicate track reference"));
    }
    const TrackPatch &patch = input.patch;
    if (patch.title.is_clear()) {
      return R::failure(make_error(ErrorCode::InvalidRequest,
                                   "track title cannot be cleared"));
    }
    if (patch.title.is_set() && !has_text(patch.title.value)) {
      return R::failure(make_error(ErrorCode::InvalidRequest,
                                   "track title must not be empty"));
    }
    if (patch.track_no.is_set() && patch.track_no.value < 0) {
      return R::failure(make_error(ErrorCode::InvalidRequest,
                                   "track_no must be non-negative"));
    }
    if (patch.disc_no.is_set() && patch.disc_no.value <= 0) {
      return R::failure(make_error(ErrorCode::InvalidRequest,
                                   "disc_no must be positive"));
    }
    if (patch.artists.is_set()) {
      std::unordered_set<int> seen_artists;
      for (const ArtistRef &artist : patch.artists.value) {
        const auto artist_id = checked_ref_id(*this, library_id_, artist,
                                              EntityType::Artist, "artist");
        if (!artist_id.ok()) {
          return R::failure(artist_id.error());
        }
        if (!seen_artists.insert(artist_id.value()).second) {
          return R::failure(make_error(ErrorCode::InvalidRequest,
                                       "duplicate artist reference in track"));
        }
      }
    }
    if (patch.album.is_set()) {
      const auto album_id = checked_ref_id(*this, library_id_,
                                           patch.album.value, EntityType::Album,
                                           "album");
      if (!album_id.ok()) {
        return R::failure(album_id.error());
      }
    }
  }

  std::vector<int> ids;
  ids.reserve(inputs.size());
  try {
    db::Transaction txn(db(), db::TransactionMode::Immediate);
    repo::TrackRepo tracks(db());
    repo::ArtistRepo artists(db());
    repo::AlbumRepo albums(db());
    for (const TrackUpdate &input : inputs) {
      const int id = *internal_id_of(input.ref);
      if (!tracks.byId(id)) {
        return R::failure(make_error(ErrorCode::NotFound, "track not found"));
      }
      const TrackPatch &patch = input.patch;
      if (patch.title.is_set()) {
        db().execute(schema::sql::kTrackUpdateTitle,
                     {patch.title.value, static_cast<std::int64_t>(id)});
      }
      if (patch.track_no.is_set()) {
        db().execute(schema::sql::kTrackUpdateTrackNo,
                     {static_cast<std::int64_t>(patch.track_no.value),
                      static_cast<std::int64_t>(id)});
      } else if (patch.track_no.is_clear()) {
        db().execute(schema::sql::kTrackUpdateTrackNo,
                     {db::Value{db::Null{}}, static_cast<std::int64_t>(id)});
      }
      if (patch.disc_no.is_set()) {
        db().execute(schema::sql::kTrackUpdateDiscNo,
                     {static_cast<std::int64_t>(patch.disc_no.value),
                      static_cast<std::int64_t>(id)});
      } else if (patch.disc_no.is_clear()) {
        db().execute(schema::sql::kTrackUpdateDiscNo,
                     {static_cast<std::int64_t>(1),
                      static_cast<std::int64_t>(id)});
      }
      if (patch.album.is_set()) {
        const auto album_id = internal_id_of(patch.album.value);
        if (!album_id || !albums.byId(*album_id)) {
          return R::failure(
              make_error(ErrorCode::NotFound, "album not found"));
        }
        db().execute(schema::sql::kTrackUpdateAlbum,
                     {static_cast<std::int64_t>(*album_id),
                      static_cast<std::int64_t>(id)});
      } else if (patch.album.is_clear()) {
        db().execute(schema::sql::kTrackUpdateAlbum,
                     {db::Value{db::Null{}}, static_cast<std::int64_t>(id)});
      }
      if (patch.artists.is_set() || patch.artists.is_clear()) {
        db().execute(schema::sql::kTrackArtistClear,
                     {static_cast<std::int64_t>(id)});
        if (patch.artists.is_set()) {
          for (std::size_t i = 0; i < patch.artists.value.size(); ++i) {
            const auto artist_id = internal_id_of(patch.artists.value[i]);
            if (!artist_id || !artists.byId(*artist_id)) {
              return R::failure(
                  make_error(ErrorCode::NotFound, "artist not found"));
            }
            db().execute(schema::sql::kTrackArtistInsertStrict,
                         {static_cast<std::int64_t>(id),
                          static_cast<std::int64_t>(*artist_id),
                          static_cast<std::int64_t>(i)});
          }
        }
      }
      ids.push_back(id);
    }
    txn.commit();
  } catch (const db::Error &error) {
    return R::failure(map_db_error(error, "update tracks"));
  } catch (const std::exception &error) {
    return R::failure(
        make_error(ErrorCode::Internal, std::string("update tracks: ") +
                                            error.what()));
  }

  for (const int id : ids) {
    invalidate_track(id);
  }
  try {
    repo::TrackRepo tracks(db());
    std::vector<repo::Track> rows;
    rows.reserve(ids.size());
    for (const int id : ids) {
      const auto row = tracks.byId(id);
      if (!row) {
        return R::failure(
            make_error(ErrorCode::Internal, "updated track disappeared"));
      }
      rows.push_back(*row);
    }
    return R::success(build_tracks(rows));
  } catch (const db::Error &error) {
    return R::failure(map_db_error(error, "read updated tracks"));
  } catch (const std::exception &error) {
    return R::failure(
        make_error(ErrorCode::Internal, std::string("read updated tracks: ") +
                                            error.what()));
  }
}

Status LocalLibrary::delete_tracks(const std::vector<TrackRef> &refs,
                                   const CallContext &) {
  if (refs.empty()) {
    return Status::success();
  }
  std::unordered_set<int> seen;
  for (const TrackRef &ref : refs) {
    const auto id = checked_ref_id(*this, library_id_, ref, EntityType::Track,
                                   "track");
    if (!id.ok()) {
      return Status::failure(id.error());
    }
    if (!seen.insert(id.value()).second) {
      return Status::failure(
          make_error(ErrorCode::InvalidRequest, "duplicate track reference"));
    }
  }
  std::vector<int> ids;
  ids.reserve(refs.size());
  try {
    db::Transaction txn(db(), db::TransactionMode::Immediate);
    repo::TrackRepo tracks(db());
    for (const TrackRef &ref : refs) {
      const int id = *internal_id_of(ref);
      if (!tracks.byId(id)) {
        return Status::failure(
            make_error(ErrorCode::NotFound, "track not found"));
      }
      if (link_member_exists(db(), ref)) {
        return Status::failure(
            make_error(ErrorCode::Conflict, "track is referenced by entity link"));
      }
      ids.push_back(id);
    }
    for (const int id : ids) {
      db().execute(schema::sql::kTrackDelete,
                   {static_cast<std::int64_t>(id)});
    }
    txn.commit();
  } catch (const db::Error &error) {
    return Status::failure(map_db_error(error, "delete tracks"));
  } catch (const std::exception &error) {
    return Status::failure(
        make_error(ErrorCode::Internal, std::string("delete tracks: ") +
                                            error.what()));
  }
  for (const int id : ids) {
    invalidate_track(id);
  }
  return Status::success();
}

Result<std::vector<Album>>
LocalLibrary::create_albums(const std::vector<AlbumCreate> &inputs,
                            const CallContext &) {
  using R = Result<std::vector<Album>>;
  if (inputs.empty()) {
    return R::success({});
  }
  for (const AlbumCreate &input : inputs) {
    if (!has_text(input.title)) {
      return R::failure(make_error(ErrorCode::InvalidRequest,
                                   "album title must not be empty"));
    }
    if (input.year.has_value() && *input.year < 0) {
      return R::failure(make_error(ErrorCode::InvalidRequest,
                                   "album year must be non-negative"));
    }
    if (input.artwork_storage_entity_id.has_value() &&
        !storage::valid_entity_id(
            trim_copy(*input.artwork_storage_entity_id))) {
      return R::failure(make_error(
          ErrorCode::InvalidRequest,
          "album artwork_storage_entity_id must be a UUID"));
    }
    std::unordered_set<int> seen_artists;
    for (const AlbumArtistRef &artist : input.album_artists) {
      const auto id = checked_ref_id(*this, library_id_, artist,
                                     EntityType::AlbumArtist, "album artist");
      if (!id.ok()) {
        return R::failure(id.error());
      }
      if (!seen_artists.insert(id.value()).second) {
        return R::failure(make_error(
            ErrorCode::InvalidRequest, "duplicate album artist reference"));
      }
    }
  }

  std::vector<int> created_ids;
  try {
    db::Transaction txn(db(), db::TransactionMode::Immediate);
    repo::ArtistRepo artists(db());
    for (const AlbumCreate &input : inputs) {
      std::vector<int> artist_ids;
      artist_ids.reserve(input.album_artists.size());
      for (const AlbumArtistRef &artist : input.album_artists) {
        const auto id = internal_id_of(artist);
        if (!id || !artists.byId(*id)) {
          return R::failure(
              make_error(ErrorCode::NotFound, "artist not found"));
        }
        artist_ids.push_back(id.value());
      }
      const std::string key = writer_artist_key(artist_ids);
      if (!db()
               .query(schema::sql::kAlbumByKey,
                      {input.title, key})
               .rows.empty()) {
        return R::failure(
            make_error(ErrorCode::Conflict, "album already exists"));
      }
      const std::optional<std::string> artwork =
          input.artwork_storage_entity_id
              ? std::optional<std::string>(
                    trim_copy(*input.artwork_storage_entity_id))
              : std::nullopt;
      db().execute(schema::sql::kAlbumInsertStrict,
                   {input.title, nullable_int(input.year), key,
                    nullable_string(artwork)});
      const int album_id = static_cast<int>(db().lastInsertId());
      for (std::size_t i = 0; i < artist_ids.size(); ++i) {
        db().execute(schema::sql::kAlbumArtistInsertStrict,
                     {static_cast<std::int64_t>(album_id),
                      static_cast<std::int64_t>(artist_ids[i]),
                      static_cast<std::int64_t>(i)});
      }
      created_ids.push_back(album_id);
    }
    txn.commit();
  } catch (const db::Error &error) {
    return R::failure(map_db_error(error, "create albums"));
  } catch (const std::exception &error) {
    return R::failure(
        make_error(ErrorCode::Internal, std::string("create albums: ") +
                                            error.what()));
  }

  try {
    repo::AlbumRepo albums(db());
    std::vector<repo::Album> rows;
    rows.reserve(created_ids.size());
    for (const int id : created_ids) {
      const auto row = albums.byId(id);
      if (!row) {
        return R::failure(
            make_error(ErrorCode::Internal, "created album disappeared"));
      }
      rows.push_back(*row);
    }
    return R::success(build_albums(rows));
  } catch (const db::Error &error) {
    return R::failure(map_db_error(error, "read created albums"));
  } catch (const std::exception &error) {
    return R::failure(
        make_error(ErrorCode::Internal, std::string("read created albums: ") +
                                            error.what()));
  }
}

Result<std::vector<Album>>
LocalLibrary::update_albums(const std::vector<AlbumUpdate> &inputs,
                            const CallContext &) {
  using R = Result<std::vector<Album>>;
  if (inputs.empty()) {
    return R::success({});
  }
  std::unordered_set<int> seen;
  for (const AlbumUpdate &input : inputs) {
    const auto id =
        checked_ref_id(*this, library_id_, input.ref, EntityType::Album,
                       "album");
    if (!id.ok()) {
      return R::failure(id.error());
    }
    if (!seen.insert(id.value()).second) {
      return R::failure(
          make_error(ErrorCode::InvalidRequest, "duplicate album reference"));
    }
    const AlbumPatch &patch = input.patch;
    if (patch.title.is_clear()) {
      return R::failure(make_error(ErrorCode::InvalidRequest,
                                   "album title cannot be cleared"));
    }
    if (patch.title.is_set() && !has_text(patch.title.value)) {
      return R::failure(make_error(ErrorCode::InvalidRequest,
                                   "album title must not be empty"));
    }
    if (patch.year.is_set() && patch.year.value < 0) {
      return R::failure(make_error(ErrorCode::InvalidRequest,
                                   "album year must be non-negative"));
    }
    if (patch.artwork_storage_entity_id.is_set() &&
        !storage::valid_entity_id(
            trim_copy(patch.artwork_storage_entity_id.value))) {
      return R::failure(make_error(
          ErrorCode::InvalidRequest,
          "album artwork_storage_entity_id must be a UUID"));
    }
    if (patch.album_artists.is_set()) {
      std::unordered_set<int> seen_artists;
      for (const AlbumArtistRef &artist : patch.album_artists.value) {
        const auto artist_id = checked_ref_id(
            *this, library_id_, artist, EntityType::AlbumArtist,
            "album artist");
        if (!artist_id.ok()) {
          return R::failure(artist_id.error());
        }
        if (!seen_artists.insert(artist_id.value()).second) {
          return R::failure(make_error(
              ErrorCode::InvalidRequest, "duplicate album artist reference"));
        }
      }
    }
  }

  std::vector<int> ids;
  try {
    db::Transaction txn(db(), db::TransactionMode::Immediate);
    repo::AlbumRepo albums(db());
    repo::ArtistRepo artists(db());
    for (const AlbumUpdate &input : inputs) {
      const int id = *internal_id_of(input.ref);
      const auto current = albums.byId(id);
      if (!current) {
        return R::failure(make_error(ErrorCode::NotFound, "album not found"));
      }
      const AlbumPatch &patch = input.patch;
      const bool artists_changed =
          patch.album_artists.is_set() || patch.album_artists.is_clear();
      std::vector<int> artist_ids = current->artist_ids;
      if (patch.album_artists.is_set()) {
        artist_ids.clear();
        for (const AlbumArtistRef &artist : patch.album_artists.value) {
          const auto artist_id = internal_id_of(artist);
          if (!artist_id || !artists.byId(*artist_id)) {
            return R::failure(
                make_error(ErrorCode::NotFound, "artist not found"));
          }
          artist_ids.push_back(*artist_id);
        }
      } else if (patch.album_artists.is_clear()) {
        artist_ids.clear();
      }
      if (patch.title.is_set() || artists_changed) {
        const std::string name =
            patch.title.is_set() ? patch.title.value : current->name;
        const std::string key = writer_artist_key(artist_ids);
        const auto conflict =
            db().query(schema::sql::kAlbumByKey, {name, key});
        if (!conflict.rows.empty() &&
            static_cast<int>(int_at(conflict.rows.front(), 0)) != id) {
          return R::failure(
              make_error(ErrorCode::Conflict, "album already exists"));
        }
        db().execute(schema::sql::kAlbumUpdateNameKey,
                     {name, key, static_cast<std::int64_t>(id)});
      }
      if (patch.year.is_set()) {
        db().execute(schema::sql::kAlbumUpdateYear,
                     {static_cast<std::int64_t>(patch.year.value),
                      static_cast<std::int64_t>(id)});
      } else if (patch.year.is_clear()) {
        db().execute(schema::sql::kAlbumUpdateYear,
                     {db::Value{db::Null{}}, static_cast<std::int64_t>(id)});
      }
      if (patch.artwork_storage_entity_id.is_set()) {
        db().execute(schema::sql::kAlbumUpdateEntity,
                     {trim_copy(patch.artwork_storage_entity_id.value),
                      static_cast<std::int64_t>(id)});
      } else if (patch.artwork_storage_entity_id.is_clear()) {
        db().execute(schema::sql::kAlbumUpdateEntity,
                     {db::Value{db::Null{}}, static_cast<std::int64_t>(id)});
      }
      if (artists_changed) {
        db().execute(schema::sql::kAlbumArtistClear,
                     {static_cast<std::int64_t>(id)});
        for (std::size_t i = 0; i < artist_ids.size(); ++i) {
          db().execute(schema::sql::kAlbumArtistInsertStrict,
                       {static_cast<std::int64_t>(id),
                        static_cast<std::int64_t>(artist_ids[i]),
                        static_cast<std::int64_t>(i)});
        }
      }
      ids.push_back(id);
    }
    txn.commit();
  } catch (const db::Error &error) {
    return R::failure(map_db_error(error, "update albums"));
  } catch (const std::exception &error) {
    return R::failure(
        make_error(ErrorCode::Internal, std::string("update albums: ") +
                                            error.what()));
  }

  for (const int id : ids) {
    invalidate_album(id);
    for (const db::Row &row :
         db().query(schema::sql::kTrackIdsByAlbum,
                    {static_cast<std::int64_t>(id)})
             .rows) {
      invalidate_track(static_cast<int>(int_at(row, 0)));
    }
    for (const db::Row &row :
         db().query(schema::sql::kAlbumArtistsByAlbumId,
                    {static_cast<std::int64_t>(id)})
             .rows) {
      invalidate_artist(static_cast<int>(int_at(row, 0)));
    }
  }
  try {
    repo::AlbumRepo albums(db());
    std::vector<repo::Album> rows;
    rows.reserve(ids.size());
    for (const int id : ids) {
      const auto row = albums.byId(id);
      if (!row) {
        return R::failure(
            make_error(ErrorCode::Internal, "updated album disappeared"));
      }
      rows.push_back(*row);
    }
    return R::success(build_albums(rows));
  } catch (const db::Error &error) {
    return R::failure(map_db_error(error, "read updated albums"));
  } catch (const std::exception &error) {
    return R::failure(
        make_error(ErrorCode::Internal, std::string("read updated albums: ") +
                                            error.what()));
  }
}

Status LocalLibrary::delete_albums(const std::vector<AlbumRef> &refs,
                                   const CallContext &) {
  if (refs.empty()) {
    return Status::success();
  }
  std::unordered_set<int> seen;
  for (const AlbumRef &ref : refs) {
    const auto id = checked_ref_id(*this, library_id_, ref, EntityType::Album,
                                   "album");
    if (!id.ok()) {
      return Status::failure(id.error());
    }
    if (!seen.insert(id.value()).second) {
      return Status::failure(
          make_error(ErrorCode::InvalidRequest, "duplicate album reference"));
    }
  }
  std::vector<int> ids;
  std::vector<int> affected_artists;
  ids.reserve(refs.size());
  try {
    db::Transaction txn(db(), db::TransactionMode::Immediate);
    repo::AlbumRepo albums(db());
    for (const AlbumRef &ref : refs) {
      const int id = *internal_id_of(ref);
      if (!albums.byId(id)) {
        return Status::failure(
            make_error(ErrorCode::NotFound, "album not found"));
      }
      const auto tracks =
          db().query(schema::sql::kAlbumTrackCount,
                     {static_cast<std::int64_t>(id)});
      if (!tracks.rows.empty() && int_at(tracks.rows.front(), 0) > 0) {
        return Status::failure(
            make_error(ErrorCode::Conflict, "album still has tracks"));
      }
      if (link_member_exists(db(), ref)) {
        return Status::failure(
            make_error(ErrorCode::Conflict, "album is referenced by entity link"));
      }
      for (const db::Row &row :
           db().query(schema::sql::kAlbumArtistsByAlbumId,
                      {static_cast<std::int64_t>(id)})
               .rows) {
        affected_artists.push_back(static_cast<int>(int_at(row, 0)));
      }
      ids.push_back(id);
    }
    for (const int id : ids) {
      db().execute(schema::sql::kAlbumDelete,
                   {static_cast<std::int64_t>(id)});
    }
    txn.commit();
  } catch (const db::Error &error) {
    return Status::failure(map_db_error(error, "delete albums"));
  } catch (const std::exception &error) {
    return Status::failure(
        make_error(ErrorCode::Internal, std::string("delete albums: ") +
                                            error.what()));
  }
  for (const int id : ids) {
    invalidate_album(id);
  }
  for (const int id : affected_artists) {
    invalidate_artist(id);
  }
  return Status::success();
}

Result<std::vector<Artist>>
LocalLibrary::create_artists(const std::vector<ArtistCreate> &inputs,
                             const CallContext &) {
  using R = Result<std::vector<Artist>>;
  if (inputs.empty()) {
    return R::success({});
  }
  std::unordered_set<std::string> names;
  for (const ArtistCreate &input : inputs) {
    if (!has_text(input.name)) {
      return R::failure(make_error(ErrorCode::InvalidRequest,
                                   "artist name must not be empty"));
    }
    if (!names.insert(input.name).second) {
      return R::failure(
          make_error(ErrorCode::Conflict, "artist name already exists"));
    }
  }

  std::vector<int> created_ids;
  try {
    db::Transaction txn(db(), db::TransactionMode::Immediate);
    for (const ArtistCreate &input : inputs) {
      if (!db().query(schema::sql::kArtistByName, {input.name}).rows.empty()) {
        return R::failure(
            make_error(ErrorCode::Conflict, "artist name already exists"));
      }
      const std::optional<std::string> sort_name =
          input.sort_name ? std::optional<std::string>(*input.sort_name)
                          : std::nullopt;
      db().execute(schema::sql::kArtistInsertStrict,
                   {input.name, nullable_string(sort_name)});
      created_ids.push_back(static_cast<int>(db().lastInsertId()));
    }
    txn.commit();
  } catch (const db::Error &error) {
    return R::failure(map_db_error(error, "create artists"));
  } catch (const std::exception &error) {
    return R::failure(
        make_error(ErrorCode::Internal, std::string("create artists: ") +
                                            error.what()));
  }

  try {
    repo::ArtistRepo artists(db());
    std::vector<repo::Artist> rows;
    rows.reserve(created_ids.size());
    for (const int id : created_ids) {
      const auto row = artists.byId(id);
      if (!row) {
        return R::failure(
            make_error(ErrorCode::Internal, "created artist disappeared"));
      }
      rows.push_back(*row);
    }
    return R::success(build_artists(rows));
  } catch (const db::Error &error) {
    return R::failure(map_db_error(error, "read created artists"));
  } catch (const std::exception &error) {
    return R::failure(
        make_error(ErrorCode::Internal, std::string("read created artists: ") +
                                            error.what()));
  }
}

Result<std::vector<Artist>>
LocalLibrary::update_artists(const std::vector<ArtistUpdate> &inputs,
                             const CallContext &) {
  using R = Result<std::vector<Artist>>;
  if (inputs.empty()) {
    return R::success({});
  }
  std::unordered_set<int> seen;
  for (const ArtistUpdate &input : inputs) {
    const auto id =
        checked_ref_id(*this, library_id_, input.ref, EntityType::Artist,
                       "artist");
    if (!id.ok()) {
      return R::failure(id.error());
    }
    if (!seen.insert(id.value()).second) {
      return R::failure(
          make_error(ErrorCode::InvalidRequest, "duplicate artist reference"));
    }
    if (input.patch.name.is_clear()) {
      return R::failure(make_error(ErrorCode::InvalidRequest,
                                   "artist name cannot be cleared"));
    }
    if (input.patch.name.is_set() && !has_text(input.patch.name.value)) {
      return R::failure(make_error(ErrorCode::InvalidRequest,
                                   "artist name must not be empty"));
    }
  }

  std::vector<int> ids;
  try {
    db::Transaction txn(db(), db::TransactionMode::Immediate);
    repo::ArtistRepo artists(db());
    for (const ArtistUpdate &input : inputs) {
      const int id = *internal_id_of(input.ref);
      const auto current = artists.byId(id);
      if (!current) {
        return R::failure(make_error(ErrorCode::NotFound, "artist not found"));
      }
      const ArtistPatch &patch = input.patch;
      const std::string name =
          patch.name.is_set() ? patch.name.value : current->name;
      const std::string sort_name =
          patch.sort_name.is_set()
              ? patch.sort_name.value
              : (patch.sort_name.is_clear() ? std::string() : current->sort_name);
      if (patch.name.is_set() && name != current->name) {
        const auto conflict = db().query(schema::sql::kArtistByName, {name});
        if (!conflict.rows.empty() &&
            static_cast<int>(int_at(conflict.rows.front(), 0)) != id) {
          return R::failure(
              make_error(ErrorCode::Conflict, "artist name already exists"));
        }
      }
      db().execute(schema::sql::kArtistUpdate,
                   {name, sort_name, static_cast<std::int64_t>(id)});
      if (patch.name.is_set() && name != current->name) {
        for (const db::Row &row :
             db().query(schema::sql::kArtistAlbumsByArtistId,
                        {static_cast<std::int64_t>(id)})
                 .rows) {
          const int album_id = static_cast<int>(int_at(row, 0));
          const auto album = repo::AlbumRepo(db()).byId(album_id);
          if (!album) {
            continue;
          }
          const std::string key = writer_artist_key(album->artist_ids);
          const auto conflict =
              db().query(schema::sql::kAlbumByKey, {album->name, key});
          if (!conflict.rows.empty() &&
              static_cast<int>(int_at(conflict.rows.front(), 0)) != album_id) {
            return R::failure(
                make_error(ErrorCode::Conflict, "album already exists"));
          }
          db().execute(schema::sql::kAlbumUpdateArtistKey,
                       {key, static_cast<std::int64_t>(album_id)});
        }
      }
      ids.push_back(id);
    }
    txn.commit();
  } catch (const db::Error &error) {
    return R::failure(map_db_error(error, "update artists"));
  } catch (const std::exception &error) {
    return R::failure(
        make_error(ErrorCode::Internal, std::string("update artists: ") +
                                            error.what()));
  }

  for (const int id : ids) {
    invalidate_artist(id);
    for (const db::Row &row :
         db().query(schema::sql::kTrackIdsByArtist,
                    {static_cast<std::int64_t>(id)})
             .rows) {
      invalidate_track(static_cast<int>(int_at(row, 0)));
    }
    for (const db::Row &row :
         db().query(schema::sql::kArtistAlbumsByArtistId,
                    {static_cast<std::int64_t>(id)})
             .rows) {
      invalidate_album(static_cast<int>(int_at(row, 0)));
    }
  }
  try {
    repo::ArtistRepo artists(db());
    std::vector<repo::Artist> rows;
    rows.reserve(ids.size());
    for (const int id : ids) {
      const auto row = artists.byId(id);
      if (!row) {
        return R::failure(
            make_error(ErrorCode::Internal, "updated artist disappeared"));
      }
      rows.push_back(*row);
    }
    return R::success(build_artists(rows));
  } catch (const db::Error &error) {
    return R::failure(map_db_error(error, "read updated artists"));
  } catch (const std::exception &error) {
    return R::failure(
        make_error(ErrorCode::Internal, std::string("read updated artists: ") +
                                            error.what()));
  }
}

Status LocalLibrary::delete_artists(const std::vector<ArtistRef> &refs,
                                    const CallContext &) {
  if (refs.empty()) {
    return Status::success();
  }
  std::unordered_set<int> seen;
  for (const ArtistRef &ref : refs) {
    const auto id = checked_ref_id(*this, library_id_, ref, EntityType::Artist,
                                   "artist");
    if (!id.ok()) {
      return Status::failure(id.error());
    }
    if (!seen.insert(id.value()).second) {
      return Status::failure(
          make_error(ErrorCode::InvalidRequest, "duplicate artist reference"));
    }
  }
  std::vector<int> ids;
  ids.reserve(refs.size());
  try {
    db::Transaction txn(db(), db::TransactionMode::Immediate);
    repo::ArtistRepo artists(db());
    for (const ArtistRef &ref : refs) {
      const int id = *internal_id_of(ref);
      if (!artists.byId(id)) {
        return Status::failure(
            make_error(ErrorCode::NotFound, "artist not found"));
      }
      const auto track_refs =
          db().query(schema::sql::kArtistTrackRefCount,
                     {static_cast<std::int64_t>(id)});
      const auto album_refs =
          db().query(schema::sql::kArtistAlbumRefCount,
                     {static_cast<std::int64_t>(id)});
      if ((!track_refs.rows.empty() && int_at(track_refs.rows.front(), 0) > 0) ||
          (!album_refs.rows.empty() && int_at(album_refs.rows.front(), 0) > 0)) {
        return Status::failure(
            make_error(ErrorCode::Conflict, "artist is still referenced"));
      }
      if (link_member_exists(db(), ref) ||
          link_member_exists_as(db(), library_id_, EntityType::AlbumArtist,
                                ref.entity_id)) {
        return Status::failure(make_error(
            ErrorCode::Conflict, "artist is referenced by entity link"));
      }
      ids.push_back(id);
    }
    for (const int id : ids) {
      db().execute(schema::sql::kArtistDelete,
                   {static_cast<std::int64_t>(id)});
    }
    txn.commit();
  } catch (const db::Error &error) {
    return Status::failure(map_db_error(error, "delete artists"));
  } catch (const std::exception &error) {
    return Status::failure(
        make_error(ErrorCode::Internal, std::string("delete artists: ") +
                                            error.what()));
  }
  for (const int id : ids) {
    invalidate_artist(id);
  }
  return Status::success();
}

Result<std::vector<Track>>
LocalLibrary::set_track_lyrics(const std::vector<TrackLyricsUpdate> &inputs,
                               const CallContext &) {
  using R = Result<std::vector<Track>>;
  if (inputs.empty()) {
    return R::success({});
  }
  std::unordered_set<int> seen;
  for (const TrackLyricsUpdate &input : inputs) {
    const auto id =
        checked_ref_id(*this, library_id_, input.ref, EntityType::Track,
                       "track");
    if (!id.ok()) {
      return R::failure(id.error());
    }
    if (!seen.insert(id.value()).second) {
      return R::failure(
          make_error(ErrorCode::InvalidRequest, "duplicate track reference"));
    }
  }

  std::vector<int> ids;
  try {
    db::Transaction txn(db(), db::TransactionMode::Immediate);
    repo::TrackRepo tracks(db());
    for (const TrackLyricsUpdate &input : inputs) {
      const int id = *internal_id_of(input.ref);
      if (!tracks.byId(id)) {
        return R::failure(make_error(ErrorCode::NotFound, "track not found"));
      }
      if (!input.text || input.text->empty()) {
        db().execute(schema::sql::kTrackLyricsDelete,
                     {static_cast<std::int64_t>(id)});
      } else {
        const bool synced = metadata::isSyncedLyrics(*input.text);
        db().execute(schema::sql::trackLyricsUpsert(db().dialect()),
                     {static_cast<std::int64_t>(id), *input.text,
                      static_cast<std::int64_t>(synced ? 1 : 0)});
      }
      ids.push_back(id);
    }
    txn.commit();
  } catch (const db::Error &error) {
    return R::failure(map_db_error(error, "set track lyrics"));
  } catch (const std::exception &error) {
    return R::failure(
        make_error(ErrorCode::Internal, std::string("set track lyrics: ") +
                                            error.what()));
  }

  for (const int id : ids) {
    invalidate_track(id);
  }
  try {
    repo::TrackRepo tracks(db());
    std::vector<repo::Track> rows;
    rows.reserve(ids.size());
    for (const int id : ids) {
      const auto row = tracks.byId(id);
      if (!row) {
        return R::failure(
            make_error(ErrorCode::Internal, "updated track disappeared"));
      }
      rows.push_back(*row);
    }
    return R::success(build_tracks(rows));
  } catch (const db::Error &error) {
    return R::failure(map_db_error(error, "read updated tracks"));
  } catch (const std::exception &error) {
    return R::failure(
        make_error(ErrorCode::Internal, std::string("read updated tracks: ") +
                                            error.what()));
  }
}

} // namespace media_library
