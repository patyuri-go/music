#include "providers/netease/netease_library.h"

#include "providers/netease/api/ids.h"
#include "cache/artwork_cache.h"
#include "cache/metadata_cache.h"
#include "media/source_ref.h"
#include "net/http_client.h"
#include "net/http_stream.h"
#include "io/byte_io.h"
#include "providers/netease/lyric_parser.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <iostream>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace media_library {
namespace {

std::int64_t now_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(system_clock::now().time_since_epoch())
      .count();
}

// 探测流的等待上限：有 deadline 时只给剩余时间，避免把整个请求拖死。
std::int64_t open_timeout_for(const CallContext &ctx,
                              std::int64_t fallback_ms) {
  if (!ctx.deadline_ms().has_value()) {
    return fallback_ms;
  }
  using namespace std::chrono;
  const std::int64_t now =
      duration_cast<milliseconds>(steady_clock::now().time_since_epoch())
          .count();
  const std::int64_t left = *ctx.deadline_ms() - now;
  if (left <= 0) {
    return 1;
  }
  // 请求预算与库自身的传输上限取小：流式请求的 30s setup 预算不该把
  // 存储原本的 1.2s 超时放松掉。
  return std::min(left, fallback_ms);
}

// 探针阶段的放弃判据：库把流交给 HTTP 层之前，客户端断开或预算耗尽
// 也要能立刻停掉上游。lambda 捕获令牌（而不是 ctx 引用），因为调用
// 可能发生在发起请求的栈帧之外。
// 验证任务持有的是任务池的取消令牌；CallContext 只需要在本次同步调用期间
// 借用它，不拥有生命周期。
CallContext background_context(RequestCancel &cancel) {
  CallContext ctx;
  ctx.cancel = std::shared_ptr<RequestCancel>(&cancel, [](RequestCancel *) {});
  return ctx;
}

http_client::CancelHook abandon_hook(const CallContext &ctx) {
  std::shared_ptr<RequestCancel> cancel = ctx.cancel;
  if (cancel == nullptr) {
    return {};
  }
  return [cancel]() { return cancel->should_stop(); };
}

// publishTime 是毫秒时间戳；0/缺省视为「无日期」，不猜。
std::optional<std::string> date_of(std::int64_t publish_time_ms) {
  if (publish_time_ms <= 0) {
    return std::nullopt;
  }
  const std::time_t seconds = static_cast<std::time_t>(publish_time_ms / 1000);
  std::tm utc{};
  if (gmtime_r(&seconds, &utc) == nullptr) {
    return std::nullopt;
  }
  char buffer[16] = {};
  const std::size_t written =
      std::strftime(buffer, sizeof(buffer), "%Y-%m-%d", &utc);
  if (written == 0) {
    return std::nullopt;
  }
  return std::string(buffer, written);
}

std::optional<int> year_of(std::int64_t publish_time_ms) {
  const auto date = date_of(publish_time_ms);
  if (!date.has_value() || date->size() < 4) {
    return std::nullopt;
  }
  return std::stoi(date->substr(0, 4));
}

// 分页游标：网易云全部是 offset 分页，游标就是十进制偏移量。
std::int64_t offset_of(const std::optional<std::string> &cursor) {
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

std::optional<int> positive_or_nullopt(int value) {
  return value > 0 ? std::optional<int>(value) : std::nullopt;
}

// 备注字段按 `|` 拆段并去空白/去重。平台把「原曲《…》|动画《…》」
// 塞在一条 alia 里，UI 上应该各占一对括号。
std::vector<std::string> split_notes(const std::vector<std::string> &items) {
  std::vector<std::string> out;
  for (const std::string &raw : items) {
    std::size_t begin = 0;
    while (true) {
      const std::size_t bar = raw.find('|', begin);
      std::string piece = raw.substr(
          begin, bar == std::string::npos ? std::string::npos : bar - begin);
      const std::size_t first = piece.find_first_not_of(" \t\r\n");
      const std::size_t last = piece.find_last_not_of(" \t\r\n");
      piece = first == std::string::npos
                  ? std::string()
                  : piece.substr(first, last - first + 1);
      if (!piece.empty() &&
          std::find(out.begin(), out.end(), piece) == out.end()) {
        out.push_back(std::move(piece));
      }
      if (bar == std::string::npos) {
        break;
      }
      begin = bar + 1;
    }
  }
  return out;
}

// tags 可能是空串、逗号分隔串或数组；只有非空项才进 genres。
std::vector<std::string> genres_of(const std::vector<std::string> &tags) {
  std::vector<std::string> genres;
  constexpr std::size_t kMaxGenres = 8;
  for (const std::string &tag : tags) {
    if (tag.empty()) {
      continue;
    }
    if (std::find(genres.begin(), genres.end(), tag) != genres.end()) {
      continue;
    }
    genres.push_back(tag);
    if (genres.size() >= kMaxGenres) {
      break;
    }
  }
  return genres;
}

// 音质档位从高到低：hr → sq → h → m → l。平台只给「可选清单」，
// 不代表当前账号真能播这一档，真实音质由 /song/url/v1 决定。
const api_enhanced::NeteaseQuality *
pick_quality(const api_enhanced::NeteaseSong &song) {
  if (song.hr.present) {
    return &song.hr;
  }
  if (song.sq.present) {
    return &song.sq;
  }
  if (song.h.present) {
    return &song.h;
  }
  if (song.m.present) {
    return &song.m;
  }
  if (song.l.present) {
    return &song.l;
  }
  return nullptr;
}

AudioInfo audio_of(const api_enhanced::NeteaseSong &song) {
  AudioInfo audio;
  const api_enhanced::NeteaseQuality *quality = pick_quality(song);
  if (quality == nullptr) {
    return audio;
  }
  if (quality->br > 0) {
    audio.bitrate_kbps = static_cast<int>(quality->br / 1000);
  }
  if (quality->sample_rate > 0) {
    audio.sample_rate = static_cast<int>(quality->sample_rate);
  }
  if (quality->size > 0) {
    audio.size_bytes = quality->size;
  }
  // hr/sq 是无损档（fid 决定容器），其余是 mp3。
  const bool lossless = quality == &song.hr || quality == &song.sq;
  audio.format = lossless ? "flac" : "mp3";
  return audio;
}

std::string mime_of(const std::string &format) {
  if (format == "flac" || format == "wav" || format == "ape") {
    return "audio/flac";
  }
  return "audio/mpeg";
}

// 名字过滤沿用本地库语义：小写化后全等，避免「周杰伦」命中「周杰伦的徒弟」。
bool contains_name(const std::vector<ArtistLink> &links,
                   const std::string &needle) {
  return std::any_of(
      links.begin(), links.end(), [&needle](const ArtistLink &link) {
        return link.name.size() == needle.size() &&
               std::equal(link.name.begin(), link.name.end(), needle.begin(),
                          [](char a, char b) {
                            return std::tolower(
                                       static_cast<unsigned char>(a)) ==
                                   std::tolower(static_cast<unsigned char>(b));
                          });
      });
}

bool contains_name(const std::vector<AlbumArtistLink> &links,
                   const std::string &needle) {
  return std::any_of(
      links.begin(), links.end(), [&needle](const AlbumArtistLink &link) {
        return link.name.size() == needle.size() &&
               std::equal(link.name.begin(), link.name.end(), needle.begin(),
                          [](char a, char b) {
                            return std::tolower(
                                       static_cast<unsigned char>(a)) ==
                                   std::tolower(static_cast<unsigned char>(b));
                          });
      });
}

} // namespace

NeteaseLibrary::NeteaseLibrary(
    std::string library_id, std::string display_name,
    std::shared_ptr<api_enhanced::NeteaseClient> client, std::string uid,
    std::shared_ptr<CacheLibrary> cache,
    std::shared_ptr<IMetadataCache> metadata_cache,
    std::chrono::milliseconds metadata_ttl)
    : library_id_(std::move(library_id)),
      display_name_(std::move(display_name)), client_(std::move(client)),
      uid_(std::move(uid)), cache_library_(std::move(cache)),
      metadata_cache_(std::move(metadata_cache)), metadata_ttl_(metadata_ttl) {}

void NeteaseLibrary::set_cache_library(std::shared_ptr<CacheLibrary> cache) {
  cache_library_ = std::move(cache);
}

void NeteaseLibrary::initialize() {
  auto self = shared_from_this();
  // 注册顺序与 LocalLibrary 一致：目录 → 搜索 → 播放 → 歌词 → 封面。
  register_capability<CatalogReader>(self);
  register_capability<Searcher>(self);
  register_capability<InfoProvider>(self);
  register_capability<StreamResolver>(self);
  register_capability<LyricsProvider>(self);
  register_capability<ArtworkProvider>(self);
  register_capability<ArtworkBytes>(self);
  register_capability<PlaylistReader>(self);
  register_capability<PlaylistWriter>(self);
}

LibraryIdentity NeteaseLibrary::identity() const {
  return LibraryIdentity{library_id_, display_name_, "netease"};
}

CapabilitySet NeteaseLibrary::capabilities() const {
  CapabilitySet set;
  // 11 项全部显式列出：缺项会被上层当成「没声明」而静默跳过，
  // 显式的 false 才能让 /api/v1/libraries 如实反映现状。
  const auto add = [&set](CapabilityId id, bool supported,
                          std::optional<ErrorCode> reason) {
    CapabilityState state;
    state.id = id;
    state.supported = supported;
    state.available = supported;
    state.reason = reason;
    set.items.push_back(std::move(state));
  };
  // N2 打开只读目录、搜索与直链解析；N4 补歌词与封面；歌单在 N5。
  add(CapabilityId::CatalogRead, true, std::nullopt);
  add(CapabilityId::Search, true, std::nullopt);
  add(CapabilityId::StreamResolve, true, std::nullopt);
  add(CapabilityId::LyricsRead, true, std::nullopt);
  add(CapabilityId::ArtworkRead, true, std::nullopt);
  add(CapabilityId::PlaylistRead, true, std::nullopt);
  add(CapabilityId::PlaylistWrite, true, std::nullopt);
  add(CapabilityId::FavoriteRead, false, ErrorCode::Unsupported);
  add(CapabilityId::FavoriteWrite, false, ErrorCode::Unsupported);
  add(CapabilityId::LibraryWrite, false, ErrorCode::Unsupported);
  add(CapabilityId::Auth, false, ErrorCode::Unsupported);
  return set;
}

void NeteaseLibrary::close() noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  client_.reset();
  metadata_cache_.reset();
}

HealthSnapshot NeteaseLibrary::health() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return health_;
}

void NeteaseLibrary::probe_health(const CallContext &ctx) {
  HealthSnapshot health;
  std::shared_ptr<api_enhanced::NeteaseClient> client;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    client = client_;
  }

  // 探测失败不是构造失败：把库标成不可用后照常注册，列表里仍能看到它。
  if (client == nullptr) {
    health.state = HealthState::Unavailable;
    health.reason = ErrorCode::ProviderUnavailable;
  } else {
    auto status = client->login_status(ctx);
    if (!status.ok()) {
      health.state = HealthState::Unavailable;
      health.reason = status.error().code;
    } else if (status.value().authenticated) {
      health.state = HealthState::Ok;
    } else {
      // 匿名也能搜索、拿公开歌单、播免费曲，所以不是故障。
      health.state = HealthState::Unauthenticated;
      health.reason = ErrorCode::AuthRequired;
    }
  }

  std::lock_guard<std::mutex> lock(mutex_);
  health_ = health;
}

Track NeteaseLibrary::track_from_song(
    const api_enhanced::NeteaseSong &song, const CallContext &) const {
  Track track;
  const auto ref = api_enhanced::make_ref(EntityType::Track, song.id);
  if (!ref.ok()) {
    return track;
  }
  track.ref = ref.value();
  track.title = song.name;
  track.translations = split_notes(song.translated_names);
  track.notes = split_notes(song.alias);
  track.duration_ms = song.duration_ms > 0
                          ? std::optional<std::int64_t>(song.duration_ms)
                          : std::nullopt;
  track.track_no = positive_or_nullopt(song.no);
  track.disc_no = positive_or_nullopt(song.cd);
  track.date = date_of(song.publish_time_ms);
  track.year = year_of(song.publish_time_ms);

  for (const auto &artist : song.artists) {
    auto artist_ref = api_enhanced::make_ref(EntityType::Artist, artist.id);
    if (!artist_ref.ok()) {
      continue;
    }
    track.artists.push_back(ArtistLink{artist_ref.value(), artist.name});
  }

  // 曲目只带自己的艺术家（song.ar[]），不再附带专辑艺术家。
  if (song.album.id > 0) {
    auto album_ref = api_enhanced::make_ref(EntityType::Album, song.album.id);
    if (album_ref.ok()) {
      track.album = AlbumLink{album_ref.value(), song.album.name};
    }
  }

  // 封面 owner 是专辑：网易云封面本来就是专辑封面。
  const std::string &picture = song.album.pic_url;
  if (song.album.id > 0 && !picture.empty()) {
    auto owner = api_enhanced::make_ref(EntityType::Album, song.album.id);
    if (owner.ok()) {
      track.artwork = ArtworkRef{owner.value(), "primary"};
    }
  }

  track.audio = audio_of(song);
  // 歌词按需拉取，这里只声明「有」。
  track.lyrics_available = true;

  // §4.6：限制是限制，故障是故障。只有 fee==4（需购买专辑）是「不可播」；
  // 会员门槛交给上游直链结果，客户端不再根据本地会员状态拒绝。
  if (song.fee == 4) {
    track.playable = false;
    track.restrictions.push_back(
        Restriction{RestrictionCode::CopyrightUnavailable, "需购买专辑"});
  }
  return track;
}

Album NeteaseLibrary::album_from_brief(
    const api_enhanced::NeteaseAlbumBrief &brief) const {
  Album album;
  const auto ref = api_enhanced::make_ref(EntityType::Album, brief.id);
  if (!ref.ok()) {
    return album;
  }
  album.ref = ref.value();
  album.title = brief.name;
  album.date = date_of(brief.publish_time_ms);
  album.year = year_of(brief.publish_time_ms);
  album.genres = genres_of(brief.tags);
  for (const auto &artist : brief.artists) {
    auto artist_ref =
        api_enhanced::make_ref(EntityType::AlbumArtist, artist.id);
    if (!artist_ref.ok()) {
      continue;
    }
    album.artists.push_back(AlbumArtistLink{artist_ref.value(), artist.name});
  }
  if (brief.id > 0 && !brief.pic_url.empty()) {
    album.artwork = ArtworkRef{album.ref, "primary"};
  }
  return album;
}

Artist NeteaseLibrary::artist_from_brief(
    const api_enhanced::NeteaseArtist &brief) const {
  Artist artist;
  const auto ref = api_enhanced::make_ref(EntityType::Artist, brief.id);
  if (!ref.ok()) {
    return artist;
  }
  artist.ref = ref.value();
  artist.name = brief.name;
  artist.sort_name = brief.name;
  if (!brief.pic_url.empty()) {
    artist.artwork = ArtworkRef{artist.ref, "primary"};
  }
  return artist;
}

Result<std::vector<TrackBatchItem>>
NeteaseLibrary::get_tracks(const std::vector<TrackRef> &refs,
                           const CallContext &ctx) {
  using R = Result<std::vector<TrackBatchItem>>;
  if (refs.empty()) {
    return R::success(std::vector<TrackBatchItem>{});
  }

  std::vector<std::int64_t> unique_ids;
  std::vector<TrackRef> unique_refs;
  std::vector<std::size_t> input_to_unique;
  std::unordered_map<std::int64_t, std::size_t> index_of;
  unique_ids.reserve(refs.size());
  unique_refs.reserve(refs.size());
  input_to_unique.reserve(refs.size());

  for (const TrackRef &ref : refs) {
    if (ref.entity_type != EntityType::Track ||
        ref.library_id != library_id_) {
      Error error = Error::make(ErrorCode::InvalidRequest,
                                "invalid track reference: " + to_string(ref));
      error.library_id = library_id_;
      return R::failure(std::move(error));
    }
    const auto id = api_enhanced::parse_platform_id(ref.entity_id);
    if (!id.ok()) {
      Error error = id.error();
      error.library_id = library_id_;
      return R::failure(std::move(error));
    }
    const auto inserted = index_of.emplace(id.value(), unique_ids.size());
    if (inserted.second) {
      unique_ids.push_back(id.value());
      unique_refs.push_back(ref);
    }
    input_to_unique.push_back(inserted.first->second);
  }

  std::shared_ptr<api_enhanced::NeteaseClient> client;
  std::shared_ptr<IMetadataCache> cache;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    client = client_;
    cache = metadata_cache_;
  }
  if (client == nullptr) {
    return R::failure(Error::make(ErrorCode::ProviderUnavailable,
                                  "netease client is closed"));
  }

  if (cache == nullptr || metadata_ttl_.count() <= 0) {
    auto fetched = fetch_tracks(client, unique_ids, ctx);
    if (!fetched.ok()) {
      return R::failure(fetched.error());
    }
    auto items = std::move(fetched).value();
    if (items.size() != unique_ids.size()) {
      return R::failure(Error::make(
          ErrorCode::Internal, "netease batch returned wrong item count"));
    }
    std::vector<TrackBatchItem> out;
    out.reserve(input_to_unique.size());
    for (const std::size_t index : input_to_unique) {
      out.push_back(items[index]);
    }
    return R::success(std::move(out));
  }

  std::vector<MetadataCacheKey> cache_keys;
  cache_keys.reserve(unique_refs.size());
  auto id_by_cache_id =
      std::make_shared<std::unordered_map<std::string, std::int64_t>>();
  id_by_cache_id->reserve(unique_refs.size());
  for (std::size_t i = 0; i < unique_refs.size(); ++i) {
    const std::string cache_id = to_string(unique_refs[i]);
    cache_keys.push_back(MetadataCacheKey{"track", cache_id});
    id_by_cache_id->emplace(cache_id, unique_ids[i]);
  }

  auto self = shared_from_this();
  auto ids_by_key =
      std::shared_ptr<const std::unordered_map<std::string, std::int64_t>>(
          std::move(id_by_cache_id));
  auto batch_fetch =
      [self, client, ids_by_key, ctx](
          const std::vector<MetadataCacheKey> &keys)
      -> Result<std::vector<TrackBatchItem>> {
    std::vector<std::int64_t> ids;
    ids.reserve(keys.size());
    for (const MetadataCacheKey &key : keys) {
      const auto it = ids_by_key->find(key.id);
      if (it == ids_by_key->end()) {
        return Result<std::vector<TrackBatchItem>>::failure(Error::make(
            ErrorCode::Internal, "unknown track cache key: " + key.id));
      }
      ids.push_back(it->second);
    }
    return self->fetch_tracks(client, ids, ctx);
  };
  auto batch_revalidate =
      [self, client, ids_by_key](
          const std::vector<MetadataCacheKey> &keys,
          RequestCancel &cancel) -> Result<std::vector<TrackBatchItem>> {
    std::vector<std::int64_t> ids;
    ids.reserve(keys.size());
    for (const MetadataCacheKey &key : keys) {
      const auto it = ids_by_key->find(key.id);
      if (it == ids_by_key->end()) {
        return Result<std::vector<TrackBatchItem>>::failure(Error::make(
            ErrorCode::Internal, "unknown track cache key: " + key.id));
      }
      ids.push_back(it->second);
    }
    return self->fetch_tracks(client, ids, background_context(cancel));
  };

  auto cached = cache->get_tracks(
      cache_keys, MetadataCacheConfig(metadata_ttl_), std::move(batch_fetch),
      std::move(batch_revalidate));
  if (!cached.ok()) {
    return R::failure(cached.error());
  }
  auto items = std::move(cached).value();
  if (items.size() != unique_ids.size()) {
    return R::failure(Error::make(
        ErrorCode::Internal, "metadata cache returned wrong item count"));
  }
  std::vector<TrackBatchItem> out;
  out.reserve(input_to_unique.size());
  for (const std::size_t index : input_to_unique) {
    out.push_back(items[index]);
  }
  return R::success(std::move(out));
}

Result<std::vector<TrackBatchItem>> NeteaseLibrary::fetch_tracks(
    const std::shared_ptr<api_enhanced::NeteaseClient> &client,
    const std::vector<std::int64_t> &ids, const CallContext &ctx) const {
  using R = Result<std::vector<TrackBatchItem>>;
  if (ids.empty()) {
    return R::success(std::vector<TrackBatchItem>{});
  }

  auto songs = client->song_detail(ids, ctx);
  if (!songs.ok()) {
    return R::failure(songs.error());
  }
  std::unordered_map<std::int64_t, const api_enhanced::NeteaseSong *> by_id;
  by_id.reserve(songs.value().size());
  for (const api_enhanced::NeteaseSong &song : songs.value()) {
    by_id.emplace(song.id, &song);
  }

  std::string missing;
  for (const std::int64_t id : ids) {
    if (by_id.find(id) != by_id.end()) {
      continue;
    }
    if (!missing.empty()) {
      missing += ", ";
    }
    missing += std::to_string(id);
  }

  std::vector<TrackBatchItem> out;
  out.reserve(ids.size());
  for (const std::int64_t id : ids) {
    const auto it = by_id.find(id);
    if (it == by_id.end()) {
      Error error = Error::make(
          ErrorCode::NotFound, "netease tracks not found: " + missing);
      error.library_id = library_id_;
      out.push_back(TrackBatchItem::failure(std::move(error)));
      continue;
    }
    // 不再为专辑艺术家额外反查 /album：曲目只带自己的艺术家。
    out.push_back(TrackBatchItem::success(track_from_song(*it->second, ctx)));
  }
  return R::success(std::move(out));
}

Result<Album> NeteaseLibrary::get_album(const AlbumRef &ref,
                                        const CallContext &ctx) {
  using R = Result<Album>;
  std::shared_ptr<api_enhanced::NeteaseClient> client;
  std::shared_ptr<IMetadataCache> cache;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    client = client_;
    cache = metadata_cache_;
  }
  if (client == nullptr) {
    return R::failure(Error::make(ErrorCode::ProviderUnavailable,
                                  "netease client is closed"));
  }
  if (cache == nullptr || metadata_ttl_.count() <= 0) {
    return fetch_album(client, ref, ctx);
  }

  auto self = shared_from_this();
  auto fetch = [self, client, ref, ctx] {
    return self->fetch_album(client, ref, ctx);
  };
  auto revalidate = [self, client, ref](RequestCancel &cancel) {
    return self->fetch_album(client, ref, background_context(cancel));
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

Result<Album> NeteaseLibrary::fetch_album(
    const std::shared_ptr<api_enhanced::NeteaseClient> &client,
    const AlbumRef &ref, const CallContext &ctx) const {
  using R = Result<Album>;
  if (ref.entity_type != EntityType::Album || ref.library_id != library_id_) {
    return R::failure(
        Error::make(ErrorCode::InvalidRequest, "invalid album reference"));
  }
  const auto id = api_enhanced::parse_platform_id(ref.entity_id);
  if (!id.ok()) {
    return R::failure(id.error());
  }

  auto album = client->album(id.value(), ctx);
  if (!album.ok()) {
    return R::failure(album.error());
  }
  if (album.value().brief.id <= 0) {
    return R::failure(
        Error::make(ErrorCode::NotFound, "netease album not found"));
  }
  return R::success(album_from_brief(album.value().brief));
}

Result<Artist> NeteaseLibrary::get_artist(const ArtistRef &ref,
                                          const CallContext &ctx) {
  using R = Result<Artist>;
  std::shared_ptr<api_enhanced::NeteaseClient> client;
  std::shared_ptr<IMetadataCache> cache;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    client = client_;
    cache = metadata_cache_;
  }
  if (client == nullptr) {
    return R::failure(Error::make(ErrorCode::ProviderUnavailable,
                                  "netease client is closed"));
  }
  if (cache == nullptr || metadata_ttl_.count() <= 0) {
    return fetch_artist(client, ref, ctx);
  }

  auto self = shared_from_this();
  auto fetch = [self, client, ref, ctx] {
    return self->fetch_artist(client, ref, ctx);
  };
  auto revalidate = [self, client, ref](RequestCancel &cancel) {
    return self->fetch_artist(client, ref, background_context(cancel));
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

Result<Artist> NeteaseLibrary::fetch_artist(
    const std::shared_ptr<api_enhanced::NeteaseClient> &client,
    const ArtistRef &ref, const CallContext &ctx) const {
  using R = Result<Artist>;
  if (ref.entity_type != EntityType::Artist || ref.library_id != library_id_) {
    return R::failure(
        Error::make(ErrorCode::InvalidRequest, "invalid artist reference"));
  }
  const auto id = api_enhanced::parse_platform_id(ref.entity_id);
  if (!id.ok()) {
    return R::failure(id.error());
  }

  auto artist = client->artist(id.value(), ctx);
  if (!artist.ok()) {
    return R::failure(artist.error());
  }
  if (artist.value().id <= 0) {
    return R::failure(
        Error::make(ErrorCode::NotFound, "netease artist not found"));
  }
  return R::success(artist_from_brief(artist.value()));
}

Result<AlbumInfo> NeteaseLibrary::get_album_info(const AlbumRef &ref,
                                                 const CallContext &ctx) {
  using R = Result<AlbumInfo>;
  std::shared_ptr<api_enhanced::NeteaseClient> client;
  std::shared_ptr<IMetadataCache> cache;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    client = client_;
    cache = metadata_cache_;
  }
  if (client == nullptr) {
    return R::failure(Error::make(ErrorCode::ProviderUnavailable,
                                  "netease client is closed"));
  }
  if (cache == nullptr || metadata_ttl_.count() <= 0) {
    return fetch_album_info(client, ref, ctx);
  }

  auto self = shared_from_this();
  auto fetch = [self, client, ref, ctx] {
    return self->fetch_album_info(client, ref, ctx);
  };
  auto revalidate = [self, client, ref](RequestCancel &cancel) {
    return self->fetch_album_info(client, ref, background_context(cancel));
  };
  auto cached = cache->get_album_info(
      MetadataCacheKey{"album_info", to_string(ref)},
      MetadataCacheConfig(metadata_ttl_), std::move(fetch),
      std::move(revalidate));
  if (!cached.ok()) {
    return R::failure(cached.error());
  }
  return R::success(*cached.value());
}

Result<AlbumInfo> NeteaseLibrary::fetch_album_info(
    const std::shared_ptr<api_enhanced::NeteaseClient> &client,
    const AlbumRef &ref, const CallContext &ctx) const {
  using R = Result<AlbumInfo>;
  if (ref.entity_type != EntityType::Album || ref.library_id != library_id_) {
    return R::failure(
        Error::make(ErrorCode::InvalidRequest, "invalid album reference"));
  }
  const auto id = api_enhanced::parse_platform_id(ref.entity_id);
  if (!id.ok()) {
    return R::failure(id.error());
  }

  auto album = client->album(id.value(), ctx);
  if (!album.ok()) {
    return R::failure(album.error());
  }
  if (album.value().brief.id <= 0) {
    return R::failure(
        Error::make(ErrorCode::NotFound, "netease album not found"));
  }

  AlbumInfo info;
  info.ref = ref;
  info.description = album.value().brief.description;
  return R::success(std::move(info));
}

Result<ArtistInfo> NeteaseLibrary::get_artist_info(const SourceRef &ref,
                                                   const CallContext &ctx) {
  using R = Result<ArtistInfo>;
  std::shared_ptr<api_enhanced::NeteaseClient> client;
  std::shared_ptr<IMetadataCache> cache;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    client = client_;
    cache = metadata_cache_;
  }
  if (client == nullptr) {
    return R::failure(Error::make(ErrorCode::ProviderUnavailable,
                                  "netease client is closed"));
  }
  if (cache == nullptr || metadata_ttl_.count() <= 0) {
    return fetch_artist_info(client, ref, ctx);
  }

  auto self = shared_from_this();
  auto fetch = [self, client, ref, ctx] {
    return self->fetch_artist_info(client, ref, ctx);
  };
  auto revalidate = [self, client, ref](RequestCancel &cancel) {
    return self->fetch_artist_info(client, ref, background_context(cancel));
  };
  auto cached = cache->get_artist_info(
      MetadataCacheKey{"artist_info", to_string(ref)},
      MetadataCacheConfig(metadata_ttl_), std::move(fetch),
      std::move(revalidate));
  if (!cached.ok()) {
    return R::failure(cached.error());
  }
  return R::success(*cached.value());
}

Result<ArtistInfo> NeteaseLibrary::fetch_artist_info(
    const std::shared_ptr<api_enhanced::NeteaseClient> &client,
    const SourceRef &ref, const CallContext &ctx) const {
  using R = Result<ArtistInfo>;
  if ((ref.entity_type != EntityType::Artist &&
       ref.entity_type != EntityType::AlbumArtist) ||
      ref.library_id != library_id_) {
    return R::failure(
        Error::make(ErrorCode::InvalidRequest, "invalid artist reference"));
  }
  const auto id = api_enhanced::parse_platform_id(ref.entity_id);
  if (!id.ok()) {
    return R::failure(id.error());
  }

  auto artist = client->artist(id.value(), ctx);
  if (!artist.ok()) {
    return R::failure(artist.error());
  }
  if (artist.value().id <= 0) {
    return R::failure(
        Error::make(ErrorCode::NotFound, "netease artist not found"));
  }

  ArtistInfo info;
  info.ref = ref;
  info.description = artist.value().brief_desc;
  return R::success(std::move(info));
}

Result<Page<Track>> NeteaseLibrary::list_album_tracks(const AlbumRef &ref,
                                                      const PageRequest &page,
                                                      const CallContext &ctx) {
  using R = Result<Page<Track>>;
  if (ref.entity_type != EntityType::Album || ref.library_id != library_id_) {
    return R::failure(
        Error::make(ErrorCode::InvalidRequest, "invalid album reference"));
  }
  const auto id = api_enhanced::parse_platform_id(ref.entity_id);
  if (!id.ok()) {
    return R::failure(id.error());
  }

  std::shared_ptr<api_enhanced::NeteaseClient> client;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    client = client_;
  }
  if (client == nullptr) {
    return R::failure(Error::make(ErrorCode::ProviderUnavailable,
                                  "netease client is closed"));
  }

  auto album = client->album(id.value(), ctx);
  if (!album.ok()) {
    return R::failure(album.error());
  }
  if (album.value().brief.id <= 0) {
    return R::failure(
        Error::make(ErrorCode::NotFound, "netease album not found"));
  }

  // 上游一次给全，分页只是在本地切片；has_more / next_cursor 如实反映剩余。
  const auto &songs = album.value().songs;
  const std::int64_t offset = offset_of(page.cursor);
  const int limit = page.limit > 0 ? page.limit : 50;

  Page<Track> out;
  for (std::int64_t i = offset; i < static_cast<std::int64_t>(songs.size()) &&
                                static_cast<int>(out.items.size()) < limit;
       ++i) {
    out.items.push_back(track_from_song(songs[static_cast<std::size_t>(i)],
                                        ctx));
  }
  if (offset + static_cast<std::int64_t>(out.items.size()) <
      static_cast<std::int64_t>(songs.size())) {
    out.has_more = true;
    out.next_cursor =
        std::to_string(offset + static_cast<std::int64_t>(out.items.size()));
  }
  return R::success(std::move(out));
}

Result<Page<Album>> NeteaseLibrary::list_artist_albums(const ArtistRef &ref,
                                                       const PageRequest &page,
                                                       const CallContext &ctx) {
  using R = Result<Page<Album>>;
  if (ref.entity_type != EntityType::Artist || ref.library_id != library_id_) {
    return R::failure(
        Error::make(ErrorCode::InvalidRequest, "invalid artist reference"));
  }
  const auto id = api_enhanced::parse_platform_id(ref.entity_id);
  if (!id.ok()) {
    return R::failure(id.error());
  }

  std::shared_ptr<api_enhanced::NeteaseClient> client;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    client = client_;
  }
  if (client == nullptr) {
    return R::failure(Error::make(ErrorCode::ProviderUnavailable,
                                  "netease client is closed"));
  }

  const std::int64_t offset = offset_of(page.cursor);
  const int limit = std::clamp(page.limit > 0 ? page.limit : 50, 1, 100);

  auto albums =
      client->artist_albums(id.value(), limit, static_cast<int>(offset), ctx);
  if (!albums.ok()) {
    return R::failure(albums.error());
  }

  Page<Album> out;
  out.items.reserve(albums.value().items.size());
  for (const auto &brief : albums.value().items) {
    if (brief.id <= 0) {
      continue;
    }
    out.items.push_back(album_from_brief(brief));
  }
  out.has_more = albums.value().has_more;
  if (out.has_more) {
    out.next_cursor =
        std::to_string(offset + static_cast<std::int64_t>(out.items.size()));
  }
  return R::success(std::move(out));
}

Result<Page<SearchHit>> NeteaseLibrary::search(const SearchQuery &query,
                                               const CallContext &ctx) {
  using R = Result<Page<SearchHit>>;
  if (query.text.empty()) {
    return R::success(Page<SearchHit>{});
  }

  std::shared_ptr<api_enhanced::NeteaseClient> client;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    client = client_;
  }
  if (client == nullptr) {
    return R::failure(Error::make(ErrorCode::ProviderUnavailable,
                                  "netease client is closed"));
  }

  const bool all_types = query.types.empty();
  const auto wants = [&query, all_types](EntityType type) {
    return all_types || std::find(query.types.begin(), query.types.end(),
                                  type) != query.types.end();
  };
  const bool want_tracks = wants(EntityType::Track);
  const bool want_albums = wants(EntityType::Album);
  const bool want_artists =
      wants(EntityType::Artist) || wants(EntityType::AlbumArtist);
  if (!want_tracks && !want_albums && !want_artists) {
    return R::success(Page<SearchHit>{});
  }

  const int limit =
      std::clamp(query.page.limit > 0 ? query.page.limit : 50, 1, 100);
  const int offset = static_cast<int>(offset_of(query.page.cursor));

  Page<SearchHit> out;
  bool has_more = false;
  std::optional<Error> first_error;

  const auto note_error = [&first_error](const Error &error) {
    if (!first_error.has_value()) {
      first_error = error;
    }
  };

  if (ctx.stopped()) {
    return R::failure(ctx.stop_error());
  }
  if (want_tracks) {
    auto page_result = client->search_songs(query.text, limit, offset, ctx);
    if (ctx.stopped()) {
      return R::failure(ctx.stop_error());
    }
    if (!page_result.ok()) {
      note_error(page_result.error());
    } else {
      for (const auto &song : page_result.value().items) {
        Track track = track_from_song(song, ctx);
        if (track.ref.entity_id.empty()) {
          continue;
        }
        if (!query.artists.empty() &&
            !contains_name(track.artists, query.artists.front())) {
          continue;
        }
        // 曲目不再带专辑艺术家，无法按 album_artists 过滤，直接跳过该条件；
        // 专辑命中仍在下方按 album.artists 过滤。
        if (!track.playable && !query.include_unplayable) {
          continue;
        }
        SearchHit hit;
        hit.kind = EntityType::Track;
        hit.ref = track.ref;
        hit.title = track.title;
        if (!track.artists.empty()) {
          hit.subtitle = track.artists.front().name;
        }
        hit.artists = track.artists;
        hit.album_artists = track.album_artists;
        hit.album = track.album;
        hit.artwork = track.artwork;
        hit.duration_ms = track.duration_ms;
        hit.playable = track.playable;
        out.items.push_back(std::move(hit));
      }
      has_more = has_more || page_result.value().has_more;
    }
  }

  if (ctx.stopped()) {
    return R::failure(ctx.stop_error());
  }
  if (want_albums) {
    auto page_result = client->search_albums(query.text, limit, offset, ctx);
    if (ctx.stopped()) {
      return R::failure(ctx.stop_error());
    }
    if (!page_result.ok()) {
      note_error(page_result.error());
    } else {
      for (const auto &brief : page_result.value().items) {
        Album album = album_from_brief(brief);
        if (album.ref.entity_id.empty()) {
          continue;
        }
        if (!query.artists.empty() &&
            !contains_name(album.artists, query.artists.front())) {
          continue;
        }
        if (!query.album_artists.empty() &&
            !contains_name(album.artists, query.album_artists.front())) {
          continue;
        }
        SearchHit hit;
        hit.kind = EntityType::Album;
        hit.ref = album.ref;
        hit.title = album.title;
        if (!album.artists.empty()) {
          hit.subtitle = album.artists.front().name;
        }
        hit.album_artists = album.artists;
        hit.artwork = album.artwork;
        out.items.push_back(std::move(hit));
      }
      has_more = has_more || page_result.value().has_more;
    }
  }

  if (ctx.stopped()) {
    return R::failure(ctx.stop_error());
  }
  if (want_artists) {
    auto page_result = client->search_artists(query.text, limit, offset, ctx);
    if (ctx.stopped()) {
      return R::failure(ctx.stop_error());
    }
    if (!page_result.ok()) {
      note_error(page_result.error());
    } else {
      // 只要 Artist 时给出 Artist 引用；只点名 AlbumArtist 时给出
      // AlbumArtist 引用（同一个平台 ID，两种角色由调用方声明）。
      const bool as_album_artist =
          std::find(query.types.begin(), query.types.end(),
                    EntityType::AlbumArtist) != query.types.end() &&
          std::find(query.types.begin(), query.types.end(),
                    EntityType::Artist) == query.types.end();
      for (const auto &brief : page_result.value().items) {
        Artist artist = artist_from_brief(brief);
        if (artist.ref.entity_id.empty()) {
          continue;
        }
        if (!query.artists.empty() &&
            !contains_name(
                std::vector<ArtistLink>{ArtistLink{artist.ref, artist.name}},
                query.artists.front())) {
          continue;
        }
        SearchHit hit;
        if (as_album_artist) {
          auto album_artist_ref =
              api_enhanced::make_ref(EntityType::AlbumArtist, brief.id);
          if (!album_artist_ref.ok()) {
            continue;
          }
          hit.kind = EntityType::AlbumArtist;
          hit.ref = album_artist_ref.value();
          hit.album_artists.push_back(
              AlbumArtistLink{album_artist_ref.value(), artist.name});
        } else {
          hit.kind = EntityType::Artist;
          hit.ref = artist.ref;
          hit.artists.push_back(ArtistLink{artist.ref, artist.name});
        }
        hit.title = artist.name;
        hit.artwork = artist.artwork;
        out.items.push_back(std::move(hit));
      }
      has_more = has_more || page_result.value().has_more;
    }
  }

  // 只有「一个来源都没成功」才是故障；部分失败照常返回已有结果。
  if (out.items.empty() && first_error.has_value()) {
    return R::failure(*first_error);
  }
  out.has_more = has_more;
  if (has_more) {
    out.next_cursor = std::to_string(offset + limit);
  }
  return R::success(std::move(out));
}

Result<ResolvedStream>
NeteaseLibrary::resolve_playback(const TrackRef &ref, StreamIntent intent,
                                 const CallContext &ctx) {
  using R = Result<ResolvedStream>;
  if (ref.entity_type != EntityType::Track || ref.library_id != library_id_) {
    return R::failure(
        Error::make(ErrorCode::InvalidRequest, "invalid track reference"));
  }
  const auto id = api_enhanced::parse_platform_id(ref.entity_id);
  if (!id.ok()) {
    return R::failure(id.error());
  }

  std::shared_ptr<api_enhanced::NeteaseClient> client;
  std::string level;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    client = client_;
    level = client_ != nullptr ? client_->options().default_level : "exhigh";
  }
  if (client == nullptr) {
    return R::failure(Error::make(ErrorCode::ProviderUnavailable,
                                  "netease client is closed"));
  }

  // fee==4 的曲目平台不会给直链，先按「限制」而不是「故障」返回。
  auto songs = client->song_detail({id.value()}, ctx);
  if (songs.ok()) {
    const auto &list = songs.value();
    const auto it = std::find_if(list.begin(), list.end(),
                                 [&id](const api_enhanced::NeteaseSong &song) {
                                   return song.id == id.value();
                                 });
    if (it != list.end() && it->fee == 4) {
      Error error = Error::make(ErrorCode::PermissionDenied,
                                "netease track requires album purchase");
      error.restriction = RestrictionCode::CopyrightUnavailable;
      return R::failure(std::move(error));
    }
  }

  auto url = client->song_url(id.value(), level, ctx);
  if (!url.ok()) {
    return R::failure(url.error());
  }
  if (url.value().url.empty()) {
    Error error = Error::make(ErrorCode::PermissionDenied,
                              "netease track is not playable");
    error.restriction = url.value().fee == 1
                            ? RestrictionCode::VipRequired
                            : RestrictionCode::CopyrightUnavailable;
    return R::failure(std::move(error));
  }

  StreamMetadata metadata;
  metadata.owner = ref;
  metadata.quality =
      url.value().level_name.empty() ? level : url.value().level_name;
  if (url.value().bitrate > 0) {
    metadata.bitrate_kbps = static_cast<int>(url.value().bitrate / 1000);
  }
  metadata.mime_type = mime_of(url.value().type);
  if (url.value().size > 0) {
    metadata.size_bytes = url.value().size;
  }
  metadata.seekable = true;
  if (url.value().free_trial) {
    metadata.restrictions.push_back(
        Restriction{RestrictionCode::VipRequired, "仅可试听"});
  }

  if (intent == StreamIntent::MetadataOnly) {
    return R::success(ResolvedStream{std::move(metadata), nullptr});
  }

  auto probe = musicd::io::make_http_stream(
      url.value().url, metadata.mime_type,
      metadata.size_bytes > 0
          ? std::optional<std::int64_t>(metadata.size_bytes)
          : std::nullopt,
      true, open_timeout_for(ctx, 8000), 0, 0, abandon_hook(ctx));
  if (!probe.ok()) {
    return R::failure(probe.error());
  }
  auto *meta = musicd::io::as_stream_metadata(probe.value().get());
  if (meta == nullptr) {
    std::cerr << "netease stream lacks metadata capability" << std::endl;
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
      ResolvedStream{std::move(metadata), std::move(probe).value()});
}

Result<std::string>
NeteaseLibrary::picture_url(const SourceRef &owner,
                            const CallContext &ctx) const {
  using R = Result<std::string>;
  auto not_found = [] {
    return R::failure(
        Error::make(ErrorCode::NotFound, "netease artwork not found"));
  };
  std::shared_ptr<api_enhanced::NeteaseClient> client;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    client = client_;
  }
  if (client == nullptr) {
    return not_found();
  }
  const auto id = api_enhanced::platform_id_of(owner);
  if (!id.has_value()) {
    return not_found();
  }

  switch (owner.entity_type) {
  case EntityType::Album: {
    auto album = client->album(id.value(), ctx);
    if (!album.ok()) {
      return R::failure(album.error());
    }
    if (album.value().brief.pic_url.empty()) {
      return not_found();
    }
    return R::success(album.value().brief.pic_url);
  }
  case EntityType::Track: {
    auto songs = client->song_detail({id.value()}, ctx);
    if (!songs.ok()) {
      return R::failure(songs.error());
    }
    for (const auto &song : songs.value()) {
      if (song.id == id.value() && !song.album.pic_url.empty()) {
        return R::success(song.album.pic_url);
      }
    }
    return not_found();
  }
  case EntityType::Artist:
  case EntityType::AlbumArtist: {
    auto artist = client->artist(id.value(), ctx);
    if (!artist.ok()) {
      return R::failure(artist.error());
    }
    if (artist.value().pic_url.empty()) {
      return not_found();
    }
    return R::success(artist.value().pic_url);
  }
  case EntityType::Playlist: {
    auto playlist = client->playlist(id.value(), ctx);
    if (!playlist.ok()) {
      return R::failure(playlist.error());
    }
    if (playlist.value().cover_img_url.empty()) {
      return not_found();
    }
    return R::success(playlist.value().cover_img_url);
  }
  default:
    return not_found();
  }
}

Result<ArtworkRef> NeteaseLibrary::get_artwork(const SourceRef &owner,
                                               const CallContext &ctx) {
  if (owner.library_id != library_id_) {
    return Result<ArtworkRef>::failure(
        Error::make(ErrorCode::InvalidRequest, "invalid artwork owner"));
  }

  // 曲目的封面就是专辑封面：把 owner 换成专辑，与 Track::artwork 的
  // owner 口径一致。
  SourceRef target = owner;
  if (owner.entity_type == EntityType::Track) {
    std::shared_ptr<api_enhanced::NeteaseClient> client;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      client = client_;
    }
    const auto id = api_enhanced::platform_id_of(owner);
    if (client != nullptr && id.has_value()) {
      auto songs = client->song_detail({id.value()}, ctx);
      if (songs.ok()) {
        for (const auto &song : songs.value()) {
          if (song.id != id.value() || song.album.id <= 0) {
            continue;
          }
          auto album_ref =
              api_enhanced::make_ref(EntityType::Album, song.album.id);
          if (album_ref.ok()) {
            target = std::move(album_ref).value();
          }
          break;
        }
      }
    }
  }

  const auto picture = picture_url(target, ctx);
  if (!picture.ok() || picture.value().empty()) {
    return Result<ArtworkRef>::failure(
        Error::make(ErrorCode::NotFound, "netease artwork not found"));
  }
  return Result<ArtworkRef>::success(
      ArtworkRef{target, "primary"});
}

namespace {

// 网易云图片 CDN 用 param={w}y{h} 指定尺寸；URL 自带 query 时改用 &。
std::string with_artwork_param(std::string url, const std::optional<int> &width,
                               const std::optional<int> &height) {
  if (!width.has_value() || !height.has_value()) {
    return url;
  }
  url += url.find('?') == std::string::npos ? "?param=" : "&param=";
  url += std::to_string(*width);
  url.push_back('y');
  url += std::to_string(*height);
  return url;
}

// 再验证只发 HEAD：上游图片直链不返回 ETag，但会给 Content-MD5（带 param
// 的变体）或 Last-Modified。拿不到任何校验器就返回空，视为「无法判断」。
std::optional<std::string> upstream_etag(const std::string &url) {
  http_client::Url parsed;
  if (!http_client::parseUrl(url, parsed)) {
    return std::nullopt;
  }
  http_client::Client client(parsed);
  const http_client::Response response =
      client.request("HEAD", parsed.path, {}, std::string{});
  if (response.status < 200 || response.status >= 300) {
    return std::nullopt;
  }
  const std::string etag = response.header("etag");
  if (!etag.empty()) {
    return "etag:" + etag;
  }
  const std::string md5 = response.header("content-md5");
  if (!md5.empty()) {
    return "md5:" + md5;
  }
  const std::string modified = response.header("last-modified");
  if (!modified.empty()) {
    return "lm:" + modified;
  }
  return std::nullopt;
}

} // namespace

Result<ResolvedStream>
NeteaseLibrary::artwork_location(const ArtworkRef &ref, StreamIntent intent,
                                 const CallContext &ctx) {
  using R = Result<ResolvedStream>;

  const std::string mime = "image/jpeg";
  StreamMetadata metadata;
  metadata.owner = ref.owner;
  metadata.mime_type = mime;
  metadata.size_bytes = -1; // 远端封面长度未知，OpenStream 探测后再补
  metadata.seekable = true;

  const std::int64_t timeout = open_timeout_for(ctx, 8000);
  std::shared_ptr<CacheLibrary> cache = cache_library_;
  const ImageCacheDescriptor descriptor = image_cache_descriptor_for(ref);
  // 后台再验证：重新取当前封面 URL 再 HEAD，把上游校验值交给缓存库比较。
  // 无参闭包，失败时 ok=false，缓存库据此不刷新 validated_at。
  CacheValidator validator = [this, owner = ref.owner, width = ref.width,
                               height = ref.height, ctx]() {
    CacheValidation result;
    const auto picture = picture_url(owner, ctx);
    if (!picture.ok() || picture.value().empty()) {
      return result;
    }
    const std::optional<std::string> etag =
        upstream_etag(with_artwork_param(picture.value(), width, height));
    if (!etag.has_value()) {
      return result;
    }
    result.ok = true;
    result.etag = *etag;
    return result;
  };

  if (intent == StreamIntent::MetadataOnly) {
    // 只问版本：命中缓存时把缓存的 etag 带上，并让缓存库按节流再验证。
    if (cache != nullptr && cache->enabled()) {
      auto matched = cache->match(descriptor, validator);
      if (matched.ok() && !matched.value()->etag().empty()) {
        metadata.etag = matched.value()->etag();
      }
    }
    return R::success(ResolvedStream{std::move(metadata), nullptr});
  }
  // source 懒打开：命中时完全不请求网易云元数据；未命中才取 picture URL。
  auto source_factory = [this, owner = ref.owner, width = ref.width,
                         height = ref.height, ctx, mime, timeout,
                         abandon = abandon_hook(ctx)]()
      -> Result<std::unique_ptr<musicd::io::IByteReader>> {
    const auto picture = picture_url(owner, ctx);
    if (!picture.ok()) {
      return Result<std::unique_ptr<musicd::io::IByteReader>>::failure(
          picture.error());
    }
    // 尺寸只在上游 URL 上体现；本地不解码、不缩放。
    return musicd::io::make_http_stream(with_artwork_param(picture.value(), width, height), mime,
                            std::nullopt, true, timeout, 0, 0, abandon);
  };

  std::unique_ptr<musicd::io::IByteReader> stream;
  if (cache != nullptr && cache->enabled()) {
    auto opened = cache->open(descriptor, source_factory, mime, validator);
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
    std::cerr << "netease artwork stream lacks metadata capability" << std::endl;
    return R::failure(Error::make(ErrorCode::Internal,
                                  "stream lacks metadata capability"));
  }
  const auto ready = meta->prepare();
  if (!ready.ok()) {
    return R::failure(ready.error());
  }
  const musicd::io::StreamInfo info = meta->info();
  if (info.size_bytes >= 0) {
    metadata.size_bytes = info.size_bytes;
  }
  if (!info.mime_type.empty()) {
    metadata.mime_type = info.mime_type;
  }
  metadata.seekable = info.seekable;
  metadata.etag = info.etag;
  return R::success(
      ResolvedStream{std::move(metadata), std::move(stream)});
}

Result<Lyrics> NeteaseLibrary::get_lyrics(const TrackRef &ref,
                                          const CallContext &ctx) {
  using R = Result<Lyrics>;
  if (ref.entity_type != EntityType::Track || ref.library_id != library_id_) {
    return R::failure(
        Error::make(ErrorCode::InvalidRequest, "invalid track reference"));
  }
  const auto id = api_enhanced::parse_platform_id(ref.entity_id);
  if (!id.ok()) {
    return R::failure(id.error());
  }

  std::shared_ptr<api_enhanced::NeteaseClient> client;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    client = client_;
  }
  if (client == nullptr) {
    return R::failure(Error::make(ErrorCode::ProviderUnavailable,
                                  "netease client is closed"));
  }

  auto parsed = client->lyric(id.value(), ctx);
  if (!parsed.ok()) {
    return R::failure(parsed.error());
  }
  // pureMusic 的平台占位文本不是歌词；空正文同理。
  if (parsed.value().pure_music || parsed.value().body.empty()) {
    return R::failure(Error::make(ErrorCode::NotFound, "lyrics not found"));
  }

  // 解析交给媒体库层：客户端只交原始文本，这里统一成行/词/辅助轨。
  Lyrics lyrics = parse_platform_lyrics(ref, parsed.value().body,
                                        parsed.value().translation,
                                        parsed.value().romanization);
  if (lyrics.lines.empty()) {
    return R::failure(Error::make(ErrorCode::NotFound, "lyrics not found"));
  }
  return R::success(std::move(lyrics));
}

Result<Page<Playlist>> NeteaseLibrary::list_playlists(const PageRequest &page,
                                                      const CallContext &ctx) {
  using R = Result<Page<Playlist>>;
  if (uid_.empty()) {
    // §12 N5：没配 uid 不是「没数据」，是可操作的配置错误。
    return R::failure(Error::make(
        ErrorCode::InvalidRequest,
        "netease uid is not configured (set netease.uid or --netease-uid)"));
  }

  std::shared_ptr<api_enhanced::NeteaseClient> client;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    client = client_;
  }
  if (client == nullptr) {
    return R::failure(Error::make(ErrorCode::ProviderUnavailable,
                                  "netease client is closed"));
  }

  const std::int64_t offset = offset_of(page.cursor);
  const int limit = page.limit > 0 ? page.limit : 50;

  auto fetched =
      client->user_playlists(uid_, limit, static_cast<int>(offset), ctx);
  if (!fetched.ok()) {
    return R::failure(fetched.error());
  }

  Page<Playlist> out;
  for (const auto &item : fetched.value().items) {
    if (item.id <= 0) {
      continue;
    }
    auto ref = api_enhanced::make_ref(EntityType::Playlist, item.id);
    if (!ref.ok()) {
      continue;
    }
    Playlist playlist;
    playlist.ref = std::move(ref).value();
    playlist.name = item.name;
    playlist.description = item.description;
    // 列表只给摘要，tracks 留给 get_playlist 按需展开。
    out.items.push_back(std::move(playlist));
  }

  // 平台不严格遵守 limit/offset，实测两种表现：
  //   * uid=1 命中置顶的「喜欢的音乐」时 limit=3 会给 4 条；
  //   * 也会直接忽略 limit，limit=2 给 3 条、limit=1 给 2 条。
  // 因此这里如实转述平台结果，不按 limit 截断：截断会把平台多给的那条永久
  // 丢掉（下一段的 offset 落在平台自己的分页边界之外，实测取回 0 条）。
  // has_more 只认平台给的 more，不用「是否取满一页」去推断。
  if (!out.items.empty() && fetched.value().has_more) {
    out.has_more = true;
    out.next_cursor =
        std::to_string(offset + static_cast<std::int64_t>(out.items.size()));
  }
  return R::success(std::move(out));
}

Result<Playlist> NeteaseLibrary::get_playlist(const PlaylistRef &ref,
                                              const CallContext &ctx) {
  using R = Result<Playlist>;
  std::shared_ptr<api_enhanced::NeteaseClient> client;
  std::shared_ptr<IMetadataCache> cache;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    client = client_;
    cache = metadata_cache_;
  }
  if (client == nullptr) {
    return R::failure(Error::make(ErrorCode::ProviderUnavailable,
                                  "netease client is closed"));
  }
  if (cache == nullptr || metadata_ttl_.count() <= 0) {
    return fetch_playlist(client, ref, ctx);
  }

  auto self = shared_from_this();
  auto fetch = [self, client, ref, ctx] {
    return self->fetch_playlist(client, ref, ctx);
  };
  auto revalidate = [self, client, ref](RequestCancel &cancel) {
    return self->fetch_playlist(client, ref, background_context(cancel));
  };
  auto cached = cache->get_playlist(
      MetadataCacheKey{"playlist", to_string(ref)},
      MetadataCacheConfig(metadata_ttl_), std::move(fetch),
      std::move(revalidate));
  if (!cached.ok()) {
    return R::failure(cached.error());
  }
  return R::success(*cached.value());
}

Result<Playlist> NeteaseLibrary::fetch_playlist(
    const std::shared_ptr<api_enhanced::NeteaseClient> &client,
    const PlaylistRef &ref, const CallContext &ctx) const {
  using R = Result<Playlist>;
  if (ref.entity_type != EntityType::Playlist ||
      ref.library_id != library_id_) {
    return R::failure(
        Error::make(ErrorCode::InvalidRequest, "invalid playlist reference"));
  }
  const auto id = api_enhanced::parse_platform_id(ref.entity_id);
  if (!id.ok()) {
    return R::failure(id.error());
  }

  auto detail = client->playlist(id.value(), ctx);
  if (!detail.ok()) {
    return R::failure(detail.error());
  }
  if (detail.value().id <= 0) {
    return R::failure(
        Error::make(ErrorCode::NotFound, "netease playlist not found"));
  }

  Playlist playlist;
  playlist.ref = ref;
  playlist.name = detail.value().name;
  playlist.description = detail.value().description;

  // /playlist/track/all 不返回 more，只能按 trackCount 收敛。
  // 500/页，最多 20 页（10000 曲）作为防跑飞的硬上限。
  constexpr int kPageSize = 500;
  constexpr int kMaxPages = 20;
  const std::int64_t total = detail.value().track_count;
  for (int page_index = 0; page_index < kMaxPages; ++page_index) {
    if (ctx.stopped()) {
      return R::failure(ctx.stop_error());
    }
    const std::int64_t offset =
        static_cast<std::int64_t>(page_index) * kPageSize;
    if (total > 0 && offset >= total) {
      break;
    }
    auto fetched = client->playlist_tracks(id.value(), kPageSize,
                                           static_cast<int>(offset), ctx);
    if (ctx.stopped()) {
      return R::failure(ctx.stop_error());
    }
    if (!fetched.ok()) {
      // 已经拿到的部分仍然有价值；首屏失败才整体失败。
      if (playlist.tracks.empty()) {
        return R::failure(fetched.error());
      }
      break;
    }
    if (fetched.value().items.empty()) {
      break;
    }
    for (const auto &song : fetched.value().items) {
      if (song.id <= 0) {
        continue;
      }
      // 这里已经为造 ref 解析过整首歌，直接留下完整 Track，别让上层再查一遍。
      Track track = track_from_song(song, ctx);
      if (track.ref.entity_id.empty()) {
        continue;
      }
      playlist.tracks.push_back(std::move(track));
    }
    if (static_cast<int>(fetched.value().items.size()) < kPageSize) {
      break;
    }
  }

  return R::success(std::move(playlist));
}

namespace {

Error write_auth_required() {
  Error error = Error::make(ErrorCode::AuthRequired,
                            "netease 写歌单需要先配置 cookie");
  error.restriction = RestrictionCode::AuthRequired;
  return error;
}

Error write_readback_error(Error error, const std::string &operation,
                           const PlaylistRef &ref) {
  error.message = operation + "成功但回读歌单失败(id=" + ref.entity_id +
                  "): " + error.message;
  return error;
}

Error write_partial_error(Error error, const std::string &operation,
                          const PlaylistRef &ref) {
  error.message = operation + "未完整完成(id=" + ref.entity_id +
                  ")，可能有部分修改已生效: " + error.message;
  return error;
}

} // namespace

Result<std::shared_ptr<api_enhanced::NeteaseClient>>
NeteaseLibrary::acquire_write_client() const {
  using R = Result<std::shared_ptr<api_enhanced::NeteaseClient>>;
  std::shared_ptr<api_enhanced::NeteaseClient> client;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    client = client_;
  }
  if (client == nullptr) {
    return R::failure(Error::make(ErrorCode::ProviderUnavailable,
                                  "netease client is closed"));
  }
  if (!client->has_cookie()) {
    return R::failure(write_auth_required());
  }
  return R::success(std::move(client));
}

Result<std::int64_t>
NeteaseLibrary::playlist_id_of(const PlaylistRef &ref) const {
  using R = Result<std::int64_t>;
  if (ref.entity_type != EntityType::Playlist ||
      ref.library_id != library_id_) {
    return R::failure(
        Error::make(ErrorCode::InvalidRequest, "invalid playlist reference"));
  }
  return api_enhanced::parse_platform_id(ref.entity_id);
}

Result<Playlist> NeteaseLibrary::fetch_written_playlist(
    const std::shared_ptr<api_enhanced::NeteaseClient> &client,
    const PlaylistRef &ref, const CallContext &ctx,
    const std::string &operation) const {
  auto snapshot = fetch_playlist(client, ref, ctx);
  if (!snapshot.ok()) {
    return Result<Playlist>::failure(
        write_readback_error(snapshot.error(), operation, ref));
  }
  return snapshot;
}

void NeteaseLibrary::invalidate_playlist_cache(const PlaylistRef &ref) {
  std::shared_ptr<IMetadataCache> cache;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    cache = metadata_cache_;
  }
  if (cache != nullptr) {
    cache->invalidate(MetadataCacheKey{"playlist", to_string(ref)});
  }
}

Result<Playlist>
NeteaseLibrary::create_playlist(const std::string &name,
                                const std::string &description,
                                const CallContext &ctx) {
  using R = Result<Playlist>;
  std::lock_guard<std::mutex> write_lock(write_mutex_);

  auto client = acquire_write_client();
  if (!client.ok()) {
    return R::failure(client.error());
  }
  auto created = client.value()->create_playlist(name, ctx);
  if (!created.ok()) {
    return R::failure(created.error());
  }
  const std::int64_t id = created.value();
  const PlaylistRef ref{library_id_, EntityType::Playlist,
                        std::to_string(id)};

  if (!description.empty()) {
    auto described =
        client.value()->update_playlist_description(id, description, ctx);
    if (!described.ok()) {
      Error error = described.error();
      error.message = "歌单已创建(id=" + std::to_string(id) +
                      ") 但描述更新失败: " + error.message;
      return R::failure(std::move(error));
    }
  }

  invalidate_playlist_cache(ref);
  return fetch_written_playlist(client.value(), ref, ctx, "创建歌单");
}

Result<Playlist>
NeteaseLibrary::rename_playlist(const PlaylistRef &ref,
                                const std::string &name,
                                const CallContext &ctx) {
  using R = Result<Playlist>;
  std::lock_guard<std::mutex> write_lock(write_mutex_);

  auto client = acquire_write_client();
  if (!client.ok()) {
    return R::failure(client.error());
  }
  auto id = playlist_id_of(ref);
  if (!id.ok()) {
    return R::failure(id.error());
  }
  auto renamed = client.value()->rename_playlist(id.value(), name, ctx);
  if (!renamed.ok()) {
    return R::failure(renamed.error());
  }
  invalidate_playlist_cache(ref);
  return fetch_written_playlist(client.value(), ref, ctx, "重命名歌单");
}

Result<Playlist>
NeteaseLibrary::update_description(const PlaylistRef &ref,
                                   const std::string &description,
                                   const CallContext &ctx) {
  using R = Result<Playlist>;
  std::lock_guard<std::mutex> write_lock(write_mutex_);

  auto client = acquire_write_client();
  if (!client.ok()) {
    return R::failure(client.error());
  }
  auto id = playlist_id_of(ref);
  if (!id.ok()) {
    return R::failure(id.error());
  }
  auto updated = client.value()->update_playlist_description(
      id.value(), description, ctx);
  if (!updated.ok()) {
    return R::failure(updated.error());
  }
  invalidate_playlist_cache(ref);
  return fetch_written_playlist(client.value(), ref, ctx, "更新歌单描述");
}

Status NeteaseLibrary::delete_playlist(const PlaylistRef &ref,
                                       const CallContext &ctx) {
  std::lock_guard<std::mutex> write_lock(write_mutex_);

  auto client = acquire_write_client();
  if (!client.ok()) {
    return Status::failure(client.error());
  }
  auto id = playlist_id_of(ref);
  if (!id.ok()) {
    return Status::failure(id.error());
  }
  auto deleted = client.value()->delete_playlist(id.value(), ctx);
  if (!deleted.ok()) {
    return deleted;
  }
  invalidate_playlist_cache(ref);
  return Status::success();
}

Result<Playlist>
NeteaseLibrary::add_tracks(const PlaylistRef &ref,
                           const std::vector<TrackRef> &tracks,
                           std::optional<std::size_t> position,
                           const CallContext &ctx) {
  using R = Result<Playlist>;
  (void)position; // 当前实现只追加到末尾，忽略调用方给的位置。
  std::lock_guard<std::mutex> write_lock(write_mutex_);

  auto client = acquire_write_client();
  if (!client.ok()) {
    return R::failure(client.error());
  }
  auto id = playlist_id_of(ref);
  if (!id.ok()) {
    return R::failure(id.error());
  }

  std::vector<std::int64_t> track_ids;
  track_ids.reserve(tracks.size());
  for (const auto &track : tracks) {
    if (track.entity_type != EntityType::Track ||
        track.library_id != library_id_) {
      return R::failure(
          Error::make(ErrorCode::InvalidRequest, "invalid track reference"));
    }
    auto track_id = api_enhanced::parse_platform_id(track.entity_id);
    if (!track_id.ok()) {
      return R::failure(track_id.error());
    }
    track_ids.push_back(track_id.value());
  }

  if (track_ids.empty()) {
    return fetch_written_playlist(client.value(), ref, ctx, "读取歌单");
  }

  constexpr std::size_t kBatchSize = 100;
  for (std::size_t offset = 0; offset < track_ids.size();
       offset += kBatchSize) {
    const std::size_t end =
        std::min(offset + kBatchSize, track_ids.size());
    const std::vector<std::int64_t> batch(track_ids.begin() + offset,
                                          track_ids.begin() + end);
    auto added = client.value()->add_playlist_tracks(id.value(), batch, ctx);
    if (!added.ok()) {
      invalidate_playlist_cache(ref);
      return R::failure(
          write_partial_error(added.error(), "追加曲目", ref));
    }
  }

  invalidate_playlist_cache(ref);
  return fetch_written_playlist(client.value(), ref, ctx, "追加曲目");
}

Result<Playlist>
NeteaseLibrary::remove_tracks(const PlaylistRef &ref,
                              const std::vector<std::size_t> &indices,
                              const CallContext &ctx) {
  using R = Result<Playlist>;
  std::lock_guard<std::mutex> write_lock(write_mutex_);

  auto client = acquire_write_client();
  if (!client.ok()) {
    return R::failure(client.error());
  }
  auto id = playlist_id_of(ref);
  if (!id.ok()) {
    return R::failure(id.error());
  }

  auto current = fetch_playlist(client.value(), ref, ctx);
  if (!current.ok()) {
    return R::failure(current.error());
  }
  if (indices.empty()) {
    return R::success(std::move(current).value());
  }

  std::size_t previous = 0;
  bool first = true;
  for (const std::size_t index : indices) {
    if ((!first && index <= previous) || index >= current.value().tracks.size()) {
      return R::failure(Error::make(
          ErrorCode::InvalidRequest,
          "remove_tracks indices must be strictly ascending and in range"));
    }
    previous = index;
    first = false;
  }

  std::vector<std::int64_t> track_ids;
  track_ids.reserve(indices.size());
  for (const std::size_t index : indices) {
    const Track &track = current.value().tracks[index];
    if (track.ref.entity_type != EntityType::Track ||
        track.ref.library_id != library_id_) {
      return R::failure(
          Error::make(ErrorCode::InvalidRequest, "invalid track reference"));
    }
    auto track_id = api_enhanced::parse_platform_id(track.ref.entity_id);
    if (!track_id.ok()) {
      return R::failure(track_id.error());
    }
    // 上游按 id 删除；同一 id 只送一次，避免重复参数。
    if (std::find(track_ids.begin(), track_ids.end(), track_id.value()) ==
        track_ids.end()) {
      track_ids.push_back(track_id.value());
    }
  }

  constexpr std::size_t kBatchSize = 100;
  for (std::size_t offset = 0; offset < track_ids.size();
       offset += kBatchSize) {
    const std::size_t end =
        std::min(offset + kBatchSize, track_ids.size());
    const std::vector<std::int64_t> batch(track_ids.begin() + offset,
                                          track_ids.begin() + end);
    auto removed =
        client.value()->remove_playlist_tracks(id.value(), batch, ctx);
    if (!removed.ok()) {
      invalidate_playlist_cache(ref);
      return R::failure(
          write_partial_error(removed.error(), "删除曲目", ref));
    }
  }

  invalidate_playlist_cache(ref);
  return fetch_written_playlist(client.value(), ref, ctx, "删除曲目");
}

Result<Playlist> NeteaseLibrary::move_track(const PlaylistRef &ref,
                                            std::size_t from,
                                            std::size_t to,
                                            const CallContext &ctx) {
  (void)ref;
  (void)from;
  (void)to;
  (void)ctx;
  return Result<Playlist>::failure(Error::make(
      ErrorCode::Unsupported, "netease playlist move is not supported"));
}

Result<Playlist>
NeteaseLibrary::clear_playlist(const PlaylistRef &ref,
                               const CallContext &ctx) {
  using R = Result<Playlist>;
  std::lock_guard<std::mutex> write_lock(write_mutex_);

  auto client = acquire_write_client();
  if (!client.ok()) {
    return R::failure(client.error());
  }
  auto id = playlist_id_of(ref);
  if (!id.ok()) {
    return R::failure(id.error());
  }

  auto current = fetch_playlist(client.value(), ref, ctx);
  if (!current.ok()) {
    return R::failure(current.error());
  }
  if (current.value().tracks.empty()) {
    return R::success(std::move(current).value());
  }

  std::vector<std::int64_t> track_ids;
  track_ids.reserve(current.value().tracks.size());
  for (const Track &track : current.value().tracks) {
    if (track.ref.entity_type != EntityType::Track ||
        track.ref.library_id != library_id_) {
      return R::failure(
          Error::make(ErrorCode::InvalidRequest, "invalid track reference"));
    }
    auto track_id = api_enhanced::parse_platform_id(track.ref.entity_id);
    if (!track_id.ok()) {
      return R::failure(track_id.error());
    }
    if (std::find(track_ids.begin(), track_ids.end(), track_id.value()) ==
        track_ids.end()) {
      track_ids.push_back(track_id.value());
    }
  }

  constexpr std::size_t kBatchSize = 100;
  for (std::size_t offset = 0; offset < track_ids.size();
       offset += kBatchSize) {
    const std::size_t end =
        std::min(offset + kBatchSize, track_ids.size());
    const std::vector<std::int64_t> batch(track_ids.begin() + offset,
                                          track_ids.begin() + end);
    auto removed =
        client.value()->remove_playlist_tracks(id.value(), batch, ctx);
    if (!removed.ok()) {
      invalidate_playlist_cache(ref);
      return R::failure(
          write_partial_error(removed.error(), "清空歌单", ref));
    }
  }

  invalidate_playlist_cache(ref);
  return fetch_written_playlist(client.value(), ref, ctx, "清空歌单");
}

Result<std::shared_ptr<NeteaseLibrary>>
make_netease_library(const std::string &library_id,
                     const std::string &display_name,
                     const api_enhanced::NeteaseTransportOptions &transport,
                     const api_enhanced::NeteaseClientOptions &client_options,
                     const std::string &uid,
                     std::shared_ptr<CacheLibrary> cache,
                     std::shared_ptr<http_client::HttpTransport> http,
                     std::shared_ptr<IMetadataCache> metadata_cache) {
  // metadata_ttl_ms 现在只服务领域缓存；客户端 JSON 缓存始终关闭。
  const auto metadata_ttl =
      std::chrono::milliseconds(client_options.metadata_ttl_ms);
  api_enhanced::NeteaseClientOptions effective_client_options = client_options;
  effective_client_options.metadata_ttl_ms = 0;

  auto http_transport =
      api_enhanced::make_http_transport(transport, std::move(http));
  if (http_transport == nullptr) {
    return Result<std::shared_ptr<NeteaseLibrary>>::failure(
        Error::make(ErrorCode::InvalidRequest,
                    "netease api_base is not a valid http(s) url"));
  }

  // 每库一个节流实例：并发名额与请求间隔都是「该库自己的」。
  auto throttled = api_enhanced::make_throttled_transport(
      std::move(http_transport), transport.max_concurrency,
      transport.min_request_interval_ms);
  if (throttled == nullptr) {
    return Result<std::shared_ptr<NeteaseLibrary>>::failure(Error::make(
        ErrorCode::Internal, "netease transport is not configured"));
  }

  auto client = std::make_shared<api_enhanced::NeteaseClient>(
      std::move(throttled), std::move(effective_client_options));
  auto library = std::make_shared<NeteaseLibrary>(
      library_id, display_name, std::move(client), uid, std::move(cache),
      std::move(metadata_cache), metadata_ttl);
  library->initialize();
  library->probe_health(CallContext{});

  return Result<std::shared_ptr<NeteaseLibrary>>::success(std::move(library));
}

} // namespace media_library
