#include "routing/playlist_directory.h"

#include "media/source_ref.h"
#include "playlist/playlist.h"

#include <chrono>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace media_library {
namespace {

constexpr const char *kCursorPrefix = "pl1";
constexpr const char *kGlobalKey = "@global";

std::int64_t current_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// 5.3.10：全部来源失败时的整体错误码优先级（数字越小越优先）。
int aggregate_error_rank(ErrorCode code) noexcept {
  switch (code) {
  case ErrorCode::PermissionDenied:
    return 0;
  case ErrorCode::AuthRequired:
    return 1;
  case ErrorCode::RateLimited:
    return 2;
  case ErrorCode::ProviderUnavailable:
    return 3;
  case ErrorCode::Timeout:
    return 4;
  default:
    return 5;
  }
}

std::vector<RouteAttempt> single_hop(const std::string &library_id,
                                     std::int64_t elapsed_ms) {
  RouteAttempt attempt;
  attempt.library_id = library_id;
  attempt.ok = true;
  attempt.elapsed_ms = elapsed_ms;
  return {std::move(attempt)};
}

Sourced<Playlist> sourced_playlist(Playlist value, const PlaylistRef &ref) {
  Sourced<Playlist> output;
  output.origin.library_id = ref.library_id;
  output.origin.ref = ref;
  output.origin.chain = single_hop(ref.library_id, 0);
  output.value = std::move(value);
  return output;
}

Sourced<PlaylistSummary> sourced_summary(PlaylistSummary value,
                                         const PlaylistRef &ref) {
  Sourced<PlaylistSummary> output;
  output.origin.library_id = ref.library_id;
  output.origin.ref = ref;
  output.origin.chain = single_hop(ref.library_id, 0);
  output.value = std::move(value);
  return output;
}

Sourced<ArtworkRef> sourced_artwork(ArtworkRef value, const PlaylistRef &ref) {
  Sourced<ArtworkRef> output;
  output.origin.library_id = ref.library_id;
  output.origin.ref = ref;
  output.origin.chain = single_hop(ref.library_id, 0);
  output.value = std::move(value);
  return output;
}

Sourced<Page<Playlist>>
sourced_playlist_page(Page<Playlist> value, const std::string &library_id,
                      std::int64_t elapsed_ms) {
  Sourced<Page<Playlist>> output;
  output.origin.library_id = library_id;
  output.origin.ref.library_id = library_id;
  output.origin.ref.entity_type = EntityType::Playlist;
  output.origin.chain = single_hop(library_id, elapsed_ms);
  output.value = std::move(value);
  return output;
}

// 可作为封面描述符的实体类型；歌单本身也可以（例如网易云歌单封面）。
bool can_own_artwork(EntityType type) noexcept {
  switch (type) {
  case EntityType::Track:
  case EntityType::Album:
  case EntityType::Artist:
  case EntityType::AlbumArtist:
  case EntityType::Playlist:
    return true;
  default:
    return false;
  }
}

PlaylistSummary summarize(const Playlist &playlist) {
  PlaylistSummary summary;
  summary.ref = playlist.ref;
  summary.name = playlist.name;
  summary.description = playlist.description;
  summary.song_count = static_cast<int>(playlist.tracks.size());
  for (const Track &track : playlist.tracks) {
    summary.total_duration_ms += track.duration_ms.value_or(0);
  }
  return summary;
}

PlaylistRef global_ref(const std::string &id) {
  PlaylistRef ref;
  ref.entity_type = EntityType::Playlist;
  ref.entity_id = id;
  return ref;
}

PlaylistSummary stored_summary(const playlist::StoredPlaylist &stored) {
  PlaylistSummary summary;
  summary.ref = global_ref(stored.id);
  summary.name = stored.name;
  summary.description = stored.description;
  summary.song_count = static_cast<int>(stored.songs.size());
  for (const playlist::StoredSong &song : stored.songs) {
    summary.total_duration_ms += song.duration_ms.value_or(0);
  }
  return summary;
}

Track stored_track(const playlist::StoredSong &song) {
  Track track;
  track.ref = song.ref;
  track.title = song.title;
  track.duration_ms = song.duration_ms;
  if (!song.artist.empty()) {
    ArtistLink link;
    link.name = song.artist;
    track.artists.push_back(std::move(link));
  }
  if (!song.album_artist.empty()) {
    AlbumArtistLink link;
    link.name = song.album_artist;
    track.album_artists.push_back(std::move(link));
  }
  if (!song.album.empty()) {
    AlbumLink link;
    link.title = song.album;
    track.album = std::move(link);
  }
  return track;
}

// ---------------------------------------------------------------------------
// 聚合游标：全局歌单在前，其后按注册表顺序是各库。
// 格式：pl1|@global=<offset>|<library_id>=<offset>|<library_id>=-
// ---------------------------------------------------------------------------
struct CursorEntry {
  std::string key;
  std::int64_t offset = 0;
  bool done = false;
};

std::string encode_cursor(const std::vector<CursorEntry> &state) {
  std::string out = kCursorPrefix;
  for (const CursorEntry &entry : state) {
    out += "|";
    out += entry.key;
    out += "=";
    out += entry.done ? "-" : std::to_string(entry.offset);
  }
  return out;
}

std::vector<CursorEntry> decode_cursor(const std::optional<std::string> &text) {
  std::vector<CursorEntry> out;
  if (!text.has_value()) {
    return out;
  }
  const std::string &raw = *text;
  const std::string prefix = std::string(kCursorPrefix) + "|";
  if (raw.compare(0, prefix.size(), prefix) != 0) {
    return out;
  }
  std::size_t pos = prefix.size();
  while (pos < raw.size()) {
    const std::size_t bar = raw.find('|', pos);
    const std::string segment =
        raw.substr(pos, bar == std::string::npos ? std::string::npos : bar - pos);
    const std::size_t eq = segment.find('=');
    if (eq == std::string::npos || eq + 1 >= segment.size()) {
      return {};
    }
    CursorEntry entry;
    entry.key = segment.substr(0, eq);
    const std::string value = segment.substr(eq + 1);
    if (value == "-") {
      entry.done = true;
    } else {
      try {
        const long long parsed = std::stoll(value);
        if (parsed < 0) {
          return {};
        }
        entry.offset = parsed;
      } catch (const std::exception &) {
        return {};
      }
    }
    if (entry.key.empty()) {
      return {};
    }
    out.push_back(std::move(entry));
    if (bar == std::string::npos) {
      break;
    }
    pos = bar + 1;
  }
  return out;
}

void resume(std::vector<CursorEntry> &state, const std::vector<CursorEntry> &saved,
            const std::string &key) {
  for (const CursorEntry &previous : saved) {
    if (previous.key == key) {
      state.push_back(previous);
      return;
    }
  }
  CursorEntry entry;
  entry.key = key;
  state.push_back(std::move(entry));
}

CursorEntry *find_entry(std::vector<CursorEntry> &state, const std::string &key) {
  for (CursorEntry &entry : state) {
    if (entry.key == key) {
      return &entry;
    }
  }
  return nullptr;
}

} // namespace

// 默认实现只在本文件可见；外部只能通过 IPlaylistDirectory 使用它。
class PlaylistDirectoryImpl final : public IPlaylistDirectory {
public:
  PlaylistDirectoryImpl(std::shared_ptr<LibraryRegistry> registry,
                        std::shared_ptr<playlist::IPlaylistStore> store,
                        std::shared_ptr<MediaRouter> media_router)
      : registry_(std::move(registry)), store_(std::move(store)),
        media_router_(std::move(media_router)) {}

  Result<RoutedPage<PlaylistSummary>>
  list_playlists(const PageRequest &page, const CallContext &ctx) override;

  Result<Sourced<Page<Playlist>>>
  list_library_playlists(const std::string &library_id,
                         const PageRequest &page,
                         const CallContext &ctx) override;

  Result<Sourced<Playlist>>
  get_playlist(const PlaylistRef &ref, const CallContext &ctx) override;

  Result<Sourced<ArtworkRef>>
  resolve_playlist_artwork(const PlaylistRef &ref,
                           const CallContext &ctx) override;

  Result<Sourced<Playlist>>
  create_playlist(const std::string &library_id, const std::string &name,
                  const std::string &description,
                  const CallContext &ctx) override;

  Result<Sourced<Playlist>>
  rename_playlist(const PlaylistRef &ref, const std::string &name,
                  const CallContext &ctx) override;

  Status delete_playlist(const PlaylistRef &ref,
                         const CallContext &ctx) override;

  Result<Sourced<Playlist>>
  add_tracks(const PlaylistRef &ref, const std::vector<TrackRef> &tracks,
             std::optional<std::size_t> position,
             const CallContext &ctx) override;

  Result<Sourced<Playlist>>
  remove_tracks(const PlaylistRef &ref,
                const std::vector<std::size_t> &indices,
                const CallContext &ctx) override;

  Result<Sourced<Playlist>>
  move_track(const PlaylistRef &ref, std::size_t from, std::size_t to,
             const CallContext &ctx) override;

  Result<Sourced<Playlist>>
  clear_playlist(const PlaylistRef &ref, const CallContext &ctx) override;

  Result<Sourced<Playlist>>
  update_playlist(const PlaylistRef &ref, const PlaylistEdit &edit,
                  const CallContext &ctx) override;

  Status refresh_playlists(const std::string &library_id,
                           const CallContext &ctx) override;

private:
  // 库侧写转发：先按下发的 ref.library_id 占一个 PlaylistWrite 名额，再把
  // 请求原样交给该库的 PlaylistWriter，最后按结果记账归还。调用期间 lease
  // 一直持有，避免库里写歌单时并发名额被提前释放。
  template <typename Fn>
  auto with_writer(const std::string &library_id, const CallContext &ctx,
                   Fn &&fn) -> decltype(fn(std::declval<PlaylistWriter &>())) {
    using ResultT = decltype(fn(std::declval<PlaylistWriter &>()));
    if (registry_ == nullptr) {
      return ResultT::failure(Error::make(
          ErrorCode::ProviderUnavailable, "library registry is not configured"));
    }
    auto lease = registry_->acquire(library_id, CapabilityId::PlaylistWrite,
                                    current_ms(), ctx);
    if (!lease.ok()) {
      return ResultT::failure(lease.error());
    }
    auto writer = lease.value().library()->capability<PlaylistWriter>();
    if (!writer.has_value()) {
      Error error = Error::make(ErrorCode::Unsupported, "no playlist writer");
      error.library_id = library_id;
      lease.value().finish(error);
      return ResultT::failure(std::move(error));
    }
    ResultT result = fn(writer->get());
    if (result.ok()) {
      lease.value().finish(std::nullopt);
    } else {
      lease.value().finish(result.error());
    }
    return result;
  }

  Result<Playlist> load_global(const std::string &id, const CallContext &ctx,
                                bool hydrate_metadata);

  std::shared_ptr<LibraryRegistry> registry_;
  std::shared_ptr<playlist::IPlaylistStore> store_;
  std::shared_ptr<MediaRouter> media_router_;
};

namespace {

Result<Sourced<Playlist>> unsupported_playlist() {
  return Result<Sourced<Playlist>>::failure(
      Error::make(ErrorCode::Unsupported, "playlist writing is not implemented"));
}

Status unsupported_playlist_status() {
  return Status::failure(
      Error::make(ErrorCode::Unsupported, "playlist writing is not implemented"));
}

Result<Sourced<Playlist>> wrap(const Playlist &value, const PlaylistRef &ref) {
  return Result<Sourced<Playlist>>::success(sourced_playlist(value, ref));
}

// 库侧 PlaylistWriter 返回的完整快照直接补上 origin（引用由能力实现填）。
Result<Sourced<Playlist>> wrap_written(Result<Playlist> result) {
  if (!result.ok()) {
    return Result<Sourced<Playlist>>::failure(result.error());
  }
  Playlist value = std::move(result.value());
  const PlaylistRef ref = value.ref;
  return wrap(value, ref);
}

// Track -> 歌单条目快照。写路径用，读路径的实时补全不需要转快照。
playlist::StoredSong stored_song_from_track(const Track &track) {
  playlist::StoredSong song;
  song.ref = track.ref;
  song.title = track.title;
  song.duration_ms = track.duration_ms;
  for (const ArtistLink &artist : track.artists) {
    if (!song.artist.empty()) {
      song.artist += "; ";
    }
    song.artist += artist.name;
  }
  for (const AlbumArtistLink &artist : track.album_artists) {
    if (!song.album_artist.empty()) {
      song.album_artist += "; ";
    }
    song.album_artist += artist.name;
  }
  if (track.album.has_value()) {
    song.album = track.album->title;
  }
  return song;
}

// 把 TrackRef 解析成歌单条目快照。批量接口允许逐项失败，但写歌单要求
// 全成或全败：任一项失败就整体失败，调用方不会写入任何条目。
Result<std::vector<playlist::StoredSong>>
resolve_tracks(const std::shared_ptr<MediaRouter> &media_router,
               const std::shared_ptr<LibraryRegistry> &registry,
               const std::vector<TrackRef> &tracks, const CallContext &ctx) {
  using R = Result<std::vector<playlist::StoredSong>>;
  std::vector<playlist::StoredSong> songs;
  songs.reserve(tracks.size());
  if (tracks.empty()) {
    return R::success(std::move(songs));
  }

  // 正常生产路径走批量路由器；测试或旧装配没有 MediaRouter 时退回
  // 逐 ref 从注册表取 reader，行为与改造前一致。
  if (media_router != nullptr) {
    auto batch = media_router->get_tracks(tracks, ctx);
    if (!batch.ok()) {
      return R::failure(batch.error());
    }
    auto items = std::move(batch).value();
    if (items.size() != tracks.size()) {
      return R::failure(Error::make(
          ErrorCode::Internal, "track batch returned wrong item count"));
    }
    for (auto &item : items) {
      if (!item.ok()) {
        return R::failure(item.error());
      }
      songs.push_back(stored_song_from_track(item.value().value));
    }
    return R::success(std::move(songs));
  }

  if (registry == nullptr) {
    return R::failure(Error::make(ErrorCode::ProviderUnavailable,
                                  "library registry is not set"));
  }
  for (const TrackRef &track_ref : tracks) {
    auto lease = registry->acquire(track_ref.library_id,
                                   CapabilityId::CatalogRead, current_ms(),
                                   ctx);
    if (!lease.ok()) {
      return R::failure(lease.error());
    }
    auto catalog = lease.value().library()->capability<CatalogReader>();
    if (!catalog.has_value()) {
      Error error = Error::make(ErrorCode::Unsupported, "no catalog reader");
      error.library_id = track_ref.library_id;
      lease.value().finish(error);
      return R::failure(std::move(error));
    }
    auto got = catalog->get().get_track(track_ref, ctx);
    if (!got.ok()) {
      lease.value().finish(got.error());
      return R::failure(got.error());
    }
    lease.value().finish(std::nullopt);
    songs.push_back(stored_song_from_track(got.value()));
  }
  return R::success(std::move(songs));
}

} // namespace

Result<Playlist> PlaylistDirectoryImpl::load_global(const std::string &id,
                                                  const CallContext &ctx,
                                                  bool hydrate_metadata) {
  if (store_ == nullptr) {
    return Result<Playlist>::failure(Error::make(
        ErrorCode::ProviderUnavailable, "global playlist storage is not set"));
  }
  auto stored = store_->get(id);
  if (!stored.ok()) {
    return Result<Playlist>::failure(stored.error());
  }
  Playlist out;
  out.ref = global_ref(stored.value().id);
  out.name = stored.value().name;
  out.description = stored.value().description;
  out.tracks.reserve(stored.value().songs.size());

  // 歌单只保存曲目快照；读歌单时按曲目引用批量补全实时元数据，单首失败
  // 退回快照，不让整个歌单失败。写操作返回的播放列表只用于回执，按快照
  // 拼装即可，避免一次写请求触发整单元数据查询。
  const std::vector<playlist::StoredSong> &songs = stored.value().songs;
  std::vector<std::optional<Track>> hydrated;
  if (hydrate_metadata && media_router_ != nullptr && !songs.empty()) {
    std::vector<TrackRef> refs;
    std::vector<std::size_t> positions;
    refs.reserve(songs.size());
    positions.reserve(songs.size());
    for (std::size_t i = 0; i < songs.size(); ++i) {
      if (!songs[i].ref.entity_id.empty() &&
          !songs[i].ref.library_id.empty()) {
        refs.push_back(songs[i].ref);
        positions.push_back(i);
      }
    }
    if (ctx.stopped()) {
      return Result<Playlist>::failure(ctx.stop_error());
    }
    if (!refs.empty()) {
      auto batch = media_router_->get_tracks(refs, ctx);
      if (ctx.stopped()) {
        return Result<Playlist>::failure(ctx.stop_error());
      }
      // 批量请求级失败（非取消）按“补全失败”处理：整单保留快照，
      // 与逐首查询失败的容错语义一致。
      if (batch.ok() && batch.value().size() == positions.size()) {
        hydrated.resize(songs.size());
        auto items = std::move(batch).value();
        for (std::size_t i = 0; i < items.size(); ++i) {
          if (items[i].ok()) {
            hydrated[positions[i]] = std::move(items[i]).value().value;
          }
        }
      }
    }
  }

  for (std::size_t i = 0; i < songs.size(); ++i) {
    if (hydrate_metadata && ctx.stopped()) {
      return Result<Playlist>::failure(ctx.stop_error());
    }
    if (i < hydrated.size() && hydrated[i].has_value()) {
      out.tracks.push_back(std::move(*hydrated[i]));
    } else {
      out.tracks.push_back(stored_track(songs[i]));
    }
  }
  return Result<Playlist>::success(std::move(out));
}

Result<RoutedPage<PlaylistSummary>>
PlaylistDirectoryImpl::list_playlists(const PageRequest &page,
                                      const CallContext &ctx) {
  RoutedPage<PlaylistSummary> output;
  const int limit = page.limit > 0 ? page.limit : 50;

  std::vector<LibraryRegistration> candidates;
  if (registry_ != nullptr) {
    candidates = registry_->candidates(CapabilityId::PlaylistRead, true);
  }

  const std::vector<CursorEntry> saved = decode_cursor(page.cursor);
  std::vector<CursorEntry> state;
  resume(state, saved, kGlobalKey);
  for (const LibraryRegistration &registration : candidates) {
    resume(state, saved, registration.library_id);
  }

  std::vector<Error> failures;
  std::vector<SourceStatus> statuses;
  bool any_success = false;
  int remaining = limit;

  // 全局歌单在前：一次取全量，按游标切片。
  if (remaining > 0 && store_ != nullptr) {
    CursorEntry *entry = find_entry(state, kGlobalKey);
    if (entry != nullptr && !entry->done) {
      auto stored = store_->list();
      if (stored.ok()) {
        const std::vector<playlist::StoredPlaylist> &items = stored.value();
        const std::size_t offset = static_cast<std::size_t>(entry->offset);
        std::size_t taken = 0;
        for (std::size_t i = offset; i < items.size() &&
                                    taken < static_cast<std::size_t>(remaining);
             ++i, ++taken) {
          PlaylistSummary summary = stored_summary(items[i]);
          PlaylistRef ref = summary.ref;
          output.items.push_back(sourced_summary(std::move(summary), ref));
        }
        entry->offset += static_cast<std::int64_t>(taken);
        remaining -= static_cast<int>(taken);
        if (taken == 0 || static_cast<std::size_t>(entry->offset) >= items.size()) {
          entry->done = true;
        }
        any_success = true;
        SourceStatus status;
        status.library_id = "";
        status.item_count = static_cast<int>(taken);
        statuses.push_back(std::move(status));
      } else {
        failures.push_back(stored.error());
        entry->done = true;
      }
    }
  }

  for (const LibraryRegistration &registration : candidates) {
    CursorEntry *entry = find_entry(state, registration.library_id);
    if (entry == nullptr || entry->done) {
      continue;
    }
    if (remaining <= 0) {
      break;
    }
    if (ctx.stopped()) {
      return Result<RoutedPage<PlaylistSummary>>::failure(ctx.stop_error());
    }

    const std::int64_t started = current_ms();
    auto lease =
        registry_->acquire(registration.library_id, CapabilityId::PlaylistRead,
                           started, ctx);
    SourceStatus status;
    status.library_id = registration.library_id;
    if (!lease.ok()) {
      entry->done = true;
      status.state = source_state_from(lease.error().code);
      status.error = lease.error();
      failures.push_back(lease.error());
      output.sources.push_back(std::move(status));
      continue;
    }
    auto reader = lease.value().library()->capability<PlaylistReader>();
    if (!reader.has_value()) {
      Error error = Error::make(ErrorCode::Unsupported, "no playlist reader");
      error.library_id = registration.library_id;
      lease.value().finish(error);
      entry->done = true;
      status.state = SourceState::Unsupported;
      status.error = std::move(error);
      failures.push_back(*status.error);
      output.sources.push_back(std::move(status));
      continue;
    }

    PageRequest slice;
    slice.cursor = std::to_string(entry->offset);
    slice.limit = remaining;
    auto result = reader->get().list_playlists(slice, ctx);
    status.elapsed_ms = current_ms() - started;
    if (!result.ok()) {
      lease.value().finish(result.error());
      entry->done = true;
      status.state = source_state_from(result.error().code);
      status.error = result.error();
      failures.push_back(result.error());
      output.sources.push_back(std::move(status));
      continue;
    }
    lease.value().finish(std::nullopt);
    any_success = true;
    const std::size_t taken = result.value().items.size();
    for (Playlist &item : result.value().items) {
      PlaylistRef ref = item.ref;
      output.items.push_back(sourced_summary(summarize(item), ref));
    }
    entry->offset += static_cast<std::int64_t>(taken);
    remaining -= static_cast<int>(taken);
    if (taken == 0 || !result.value().has_more) {
      entry->done = true;
    }
    status.item_count = static_cast<int>(taken);
    output.sources.push_back(std::move(status));
  }

  if (!any_success && output.items.empty() && !failures.empty()) {
    std::size_t chosen = 0;
    for (std::size_t i = 1; i < failures.size(); ++i) {
      if (aggregate_error_rank(failures[i].code) <
          aggregate_error_rank(failures[chosen].code)) {
        chosen = i;
      }
    }
    return Result<RoutedPage<PlaylistSummary>>::failure(failures[chosen]);
  }

  bool more = false;
  for (const CursorEntry &entry : state) {
    if (!entry.done) {
      more = true;
      break;
    }
  }
  output.has_more = more;
  if (more) {
    output.next_cursor = encode_cursor(state);
  }
  return Result<RoutedPage<PlaylistSummary>>::success(std::move(output));
}

Result<Sourced<Page<Playlist>>>
PlaylistDirectoryImpl::list_library_playlists(const std::string &library_id,
                                              const PageRequest &page,
                                              const CallContext &ctx) {
  using R = Result<Sourced<Page<Playlist>>>;
  if (library_id.empty()) {
    return R::failure(
        Error::make(ErrorCode::InvalidRequest, "library id is required"));
  }
  if (registry_ == nullptr) {
    return R::failure(Error::make(ErrorCode::ProviderUnavailable,
                                  "library registry is not configured"));
  }

  const std::int64_t started = current_ms();
  auto lease = registry_->acquire(library_id, CapabilityId::PlaylistRead,
                                  started, ctx);
  if (!lease.ok()) {
    return R::failure(lease.error());
  }
  auto reader = lease.value().library()->capability<PlaylistReader>();
  if (!reader.has_value()) {
    Error error = Error::make(ErrorCode::Unsupported, "no playlist reader");
    error.library_id = library_id;
    lease.value().finish(error);
    return R::failure(std::move(error));
  }
  auto result = reader->get().list_playlists(page, ctx);
  if (!result.ok()) {
    lease.value().finish(result.error());
    return R::failure(result.error());
  }
  lease.value().finish(std::nullopt);
  return R::success(sourced_playlist_page(std::move(result).value(), library_id,
                                          current_ms() - started));
}

Result<Sourced<ArtworkRef>>
PlaylistDirectoryImpl::resolve_playlist_artwork(const PlaylistRef &ref,
                                                const CallContext &ctx) {
  if (ref.entity_type != EntityType::Playlist) {
    return Result<Sourced<ArtworkRef>>::failure(
        Error::make(ErrorCode::InvalidRequest, "invalid playlist reference"));
  }
  if (media_router_ == nullptr) {
    return Result<Sourced<ArtworkRef>>::failure(Error::make(
        ErrorCode::ProviderUnavailable, "media router is not configured"));
  }

  // 库内歌单没有独立封面字段：返回歌单自身描述符，交给既有的单源字节
  // 解析链路。这样上游错误码（如 503）不会被描述符解析吞成 NotFound。
  if (!ref.library_id.empty()) {
    ArtworkRef artwork;
    artwork.owner = ref;
    return Result<Sourced<ArtworkRef>>::success(
        sourced_artwork(std::move(artwork), ref));
  }

  if (store_ == nullptr) {
    return Result<Sourced<ArtworkRef>>::failure(Error::make(
        ErrorCode::ProviderUnavailable, "global playlist storage is not set"));
  }
  auto stored = store_->get(ref.entity_id);
  if (!stored.ok()) {
    return Result<Sourced<ArtworkRef>>::failure(stored.error());
  }

  const auto resolve_owner =
      [&](const SourceRef &owner) -> std::optional<Sourced<ArtworkRef>> {
    if (owner.library_id.empty() || !can_own_artwork(owner.entity_type)) {
      return std::nullopt;
    }
    auto artwork = media_router_->resolve_artwork(owner, ctx);
    if (!artwork.ok()) {
      return std::nullopt;
    }
    return std::move(artwork).value();
  };

  // 先认持久化的描述符；失效再按曲目顺序回退。读取不修改存储。
  if (!stored.value().artwork_ref.empty()) {
    const auto parsed = parse_ref(stored.value().artwork_ref);
    if (parsed) {
      if (auto artwork = resolve_owner(*parsed)) {
        return Result<Sourced<ArtworkRef>>::success(std::move(*artwork));
      }
    }
  }
  for (const playlist::StoredSong &song : stored.value().songs) {
    if (auto artwork = resolve_owner(song.ref)) {
      return Result<Sourced<ArtworkRef>>::success(std::move(*artwork));
    }
  }
  return Result<Sourced<ArtworkRef>>::failure(
      Error::make(ErrorCode::NotFound, "playlist artwork not found"));
}

Result<Sourced<Playlist>>
PlaylistDirectoryImpl::get_playlist(const PlaylistRef &ref,
                                    const CallContext &ctx) {
  if (ref.entity_type != EntityType::Playlist) {
    return Result<Sourced<Playlist>>::failure(
        Error::make(ErrorCode::InvalidRequest, "invalid playlist reference"));
  }
  if (ref.library_id.empty()) {
    auto loaded = load_global(ref.entity_id, ctx, true);
    if (!loaded.ok()) {
      return Result<Sourced<Playlist>>::failure(loaded.error());
    }
    return wrap(loaded.value(), loaded.value().ref);
  }

  if (registry_ == nullptr) {
    return Result<Sourced<Playlist>>::failure(Error::make(
        ErrorCode::ProviderUnavailable, "library registry is not configured"));
  }

  auto lease = registry_->acquire(ref.library_id, CapabilityId::PlaylistRead,
                                  current_ms(), ctx);
  if (!lease.ok()) {
    return Result<Sourced<Playlist>>::failure(lease.error());
  }
  auto reader = lease.value().library()->capability<PlaylistReader>();
  if (!reader.has_value()) {
    Error error = Error::make(ErrorCode::Unsupported, "no playlist reader");
    error.library_id = ref.library_id;
    lease.value().finish(error);
    return Result<Sourced<Playlist>>::failure(std::move(error));
  }
  auto result = reader->get().get_playlist(ref, ctx);
  if (ctx.stopped()) {
    return Result<Sourced<Playlist>>::failure(ctx.stop_error());
  }
  if (!result.ok()) {
    lease.value().finish(result.error());
    return Result<Sourced<Playlist>>::failure(result.error());
  }
  lease.value().finish(std::nullopt);
  const PlaylistRef source = result.value().ref;
  return wrap(result.value(), source);
}

Result<Sourced<Playlist>>
PlaylistDirectoryImpl::create_playlist(const std::string &library_id,
                                       const std::string &name,
                                       const std::string &description,
                                       const CallContext &ctx) {
  if (library_id.empty()) {
    if (store_ == nullptr) {
      return unsupported_playlist();
    }
    auto created = store_->create(name, description);
    if (!created.ok()) {
      return Result<Sourced<Playlist>>::failure(created.error());
    }
    // 新建歌单为空，不需要回查曲目。
    Playlist out;
    out.ref = global_ref(created.value().id);
    out.name = created.value().name;
    out.description = created.value().description;
    return wrap(out, out.ref);
  }

  auto written = with_writer(library_id, ctx, [&](PlaylistWriter &writer) {
    return writer.create_playlist(name, description, ctx);
  });
  return wrap_written(std::move(written));
}

Result<Sourced<Playlist>>
PlaylistDirectoryImpl::rename_playlist(const PlaylistRef &ref,
                                       const std::string &name,
                                       const CallContext &ctx) {
  if (ref.entity_type != EntityType::Playlist) {
    return Result<Sourced<Playlist>>::failure(
        Error::make(ErrorCode::InvalidRequest, "invalid playlist reference"));
  }
  if (ref.library_id.empty()) {
    if (store_ == nullptr) {
      return unsupported_playlist();
    }
    auto renamed = store_->rename(ref.entity_id, name);
    if (!renamed.ok()) {
      return Result<Sourced<Playlist>>::failure(renamed.error());
    }
    return wrap(Playlist{global_ref(renamed.value().id), renamed.value().name,
                         renamed.value().description, {}},
                global_ref(renamed.value().id));
  }
  auto written = with_writer(ref.library_id, ctx, [&](PlaylistWriter &writer) {
    return writer.rename_playlist(ref, name, ctx);
  });
  return wrap_written(std::move(written));
}

Status PlaylistDirectoryImpl::delete_playlist(const PlaylistRef &ref,
                                              const CallContext &ctx) {
  if (ref.entity_type != EntityType::Playlist) {
    return Status::failure(
        Error::make(ErrorCode::InvalidRequest, "invalid playlist reference"));
  }
  if (ref.library_id.empty()) {
    if (store_ == nullptr) {
      return unsupported_playlist_status();
    }
    return store_->remove(ref.entity_id);
  }
  return with_writer(ref.library_id, ctx, [&](PlaylistWriter &writer) {
    return writer.delete_playlist(ref, ctx);
  });
}

Result<Sourced<Playlist>>
PlaylistDirectoryImpl::add_tracks(const PlaylistRef &ref,
                                  const std::vector<TrackRef> &tracks,
                                  std::optional<std::size_t> position,
                                  const CallContext &ctx) {
  if (ref.entity_type != EntityType::Playlist) {
    return Result<Sourced<Playlist>>::failure(
        Error::make(ErrorCode::InvalidRequest, "invalid playlist reference"));
  }
  if (ref.library_id.empty()) {
    if (store_ == nullptr) {
      return unsupported_playlist();
    }
    auto resolved = resolve_tracks(media_router_, registry_, tracks, ctx);
    if (!resolved.ok()) {
      return Result<Sourced<Playlist>>::failure(resolved.error());
    }
    auto added = store_->add_songs(ref.entity_id, resolved.value(), position);
    if (!added.ok()) {
      return Result<Sourced<Playlist>>::failure(added.error());
    }
    auto loaded = load_global(added.value().id, ctx, false);
    if (!loaded.ok()) {
      return Result<Sourced<Playlist>>::failure(loaded.error());
    }
    return wrap(loaded.value(), loaded.value().ref);
  }
  auto written = with_writer(ref.library_id, ctx, [&](PlaylistWriter &writer) {
    return writer.add_tracks(ref, tracks, position, ctx);
  });
  return wrap_written(std::move(written));
}

Result<Sourced<Playlist>>
PlaylistDirectoryImpl::remove_tracks(const PlaylistRef &ref,
                                     const std::vector<std::size_t> &indices,
                                     const CallContext &ctx) {
  if (ref.entity_type != EntityType::Playlist) {
    return Result<Sourced<Playlist>>::failure(
        Error::make(ErrorCode::InvalidRequest, "invalid playlist reference"));
  }
  if (ref.library_id.empty()) {
    if (store_ == nullptr) {
      return unsupported_playlist();
    }
    auto removed = store_->remove_songs(ref.entity_id, indices);
    if (!removed.ok()) {
      return Result<Sourced<Playlist>>::failure(removed.error());
    }
    auto loaded = load_global(removed.value().id, ctx, false);
    if (!loaded.ok()) {
      return Result<Sourced<Playlist>>::failure(loaded.error());
    }
    return wrap(loaded.value(), loaded.value().ref);
  }
  auto written = with_writer(ref.library_id, ctx, [&](PlaylistWriter &writer) {
    return writer.remove_tracks(ref, indices, ctx);
  });
  return wrap_written(std::move(written));
}

Result<Sourced<Playlist>>
PlaylistDirectoryImpl::move_track(const PlaylistRef &ref, std::size_t from,
                                  std::size_t to, const CallContext &ctx) {
  if (ref.entity_type != EntityType::Playlist) {
    return Result<Sourced<Playlist>>::failure(
        Error::make(ErrorCode::InvalidRequest, "invalid playlist reference"));
  }
  if (ref.library_id.empty()) {
    if (store_ == nullptr) {
      return unsupported_playlist();
    }
    auto moved = store_->move_song(ref.entity_id, from, to);
    if (!moved.ok()) {
      return Result<Sourced<Playlist>>::failure(moved.error());
    }
    auto loaded = load_global(moved.value().id, ctx, false);
    if (!loaded.ok()) {
      return Result<Sourced<Playlist>>::failure(loaded.error());
    }
    return wrap(loaded.value(), loaded.value().ref);
  }
  auto written = with_writer(ref.library_id, ctx, [&](PlaylistWriter &writer) {
    return writer.move_track(ref, from, to, ctx);
  });
  return wrap_written(std::move(written));
}

Result<Sourced<Playlist>>
PlaylistDirectoryImpl::clear_playlist(const PlaylistRef &ref,
                                      const CallContext &ctx) {
  if (ref.entity_type != EntityType::Playlist) {
    return Result<Sourced<Playlist>>::failure(
        Error::make(ErrorCode::InvalidRequest, "invalid playlist reference"));
  }
  if (ref.library_id.empty()) {
    if (store_ == nullptr) {
      return unsupported_playlist();
    }
    auto cleared = store_->clear(ref.entity_id);
    if (!cleared.ok()) {
      return Result<Sourced<Playlist>>::failure(cleared.error());
    }
    return wrap(Playlist{global_ref(cleared.value().id), cleared.value().name,
                         cleared.value().description, {}},
                global_ref(cleared.value().id));
  }
  auto written = with_writer(ref.library_id, ctx, [&](PlaylistWriter &writer) {
    return writer.clear_playlist(ref, ctx);
  });
  return wrap_written(std::move(written));
}

Result<Sourced<Playlist>>
PlaylistDirectoryImpl::update_playlist(const PlaylistRef &ref,
                                       const PlaylistEdit &edit,
                                       const CallContext &ctx) {
  if (ref.entity_type != EntityType::Playlist) {
    return Result<Sourced<Playlist>>::failure(
        Error::make(ErrorCode::InvalidRequest, "invalid playlist reference"));
  }
  if (!ref.library_id.empty()) {
    // 库侧 writer 没有批量更新能力，这里只做能力分解：每一步仍是独立
    // 的上游写请求，任一步失败不自动回滚。
    if (edit.replace_tracks.has_value()) {
      Error error = Error::make(
          ErrorCode::Unsupported,
          "replacing all tracks is not supported for library playlists");
      error.library_id = ref.library_id;
      return Result<Sourced<Playlist>>::failure(std::move(error));
    }
    if (edit.name.has_value() && edit.name->empty()) {
      Error error = Error::make(ErrorCode::InvalidRequest,
                                "playlist name must not be empty");
      error.library_id = ref.library_id;
      return Result<Sourced<Playlist>>::failure(std::move(error));
    }

    const bool has_changes = edit.name.has_value() ||
                             edit.description.has_value() ||
                             !edit.add_tracks.empty() ||
                             !edit.remove_indices.empty();
    if (!has_changes) {
      // 没有字段要改：按读路径返回当前快照，不占写名额。
      return get_playlist(ref, ctx);
    }

    auto written =
        with_writer(ref.library_id, ctx, [&](PlaylistWriter &writer) {
          std::optional<Playlist> current;
          auto apply = [&](const char *step,
                           auto &&operation) -> std::optional<Error> {
            auto result = operation();
            if (!result.ok()) {
              Error error = result.error();
              if (current.has_value()) {
                error.message += "（前面的修改可能已生效）";
              }
              error.message = std::string(step) + "失败: " + error.message;
              if (error.library_id.empty()) {
                error.library_id = ref.library_id;
              }
              return error;
            }
            current = std::move(result).value();
            return std::nullopt;
          };

          if (!edit.remove_indices.empty()) {
            if (auto error = apply("删除曲目", [&] {
                  return writer.remove_tracks(ref, edit.remove_indices, ctx);
                })) {
              return Result<Playlist>::failure(std::move(*error));
            }
          }
          if (!edit.add_tracks.empty()) {
            if (auto error = apply("追加曲目", [&] {
                  return writer.add_tracks(ref, edit.add_tracks, std::nullopt,
                                           ctx);
                })) {
              return Result<Playlist>::failure(std::move(*error));
            }
          }
          if (edit.name.has_value()) {
            if (auto error = apply("重命名歌单", [&] {
                  return writer.rename_playlist(ref, *edit.name, ctx);
                })) {
              return Result<Playlist>::failure(std::move(*error));
            }
          }
          if (edit.description.has_value()) {
            if (auto error = apply("更新歌单描述", [&] {
                  return writer.update_description(ref, *edit.description, ctx);
                })) {
              return Result<Playlist>::failure(std::move(*error));
            }
          }

          if (!current.has_value()) {
            return Result<Playlist>::failure(Error::make(
                ErrorCode::InvalidRequest, "playlist update has no changes"));
          }
          return Result<Playlist>::success(std::move(*current));
        });
    return wrap_written(std::move(written));
  }
  if (store_ == nullptr) {
    return unsupported_playlist();
  }

  playlist::PlaylistUpdate change;
  change.name = edit.name;
  change.description = edit.description;
  change.remove_indices = edit.remove_indices;
  if (edit.replace_tracks.has_value()) {
    auto resolved =
        resolve_tracks(media_router_, registry_, *edit.replace_tracks, ctx);
    if (!resolved.ok()) {
      return Result<Sourced<Playlist>>::failure(resolved.error());
    }
    change.replace_songs = std::move(resolved.value());
  }
  if (!edit.add_tracks.empty()) {
    auto resolved =
        resolve_tracks(media_router_, registry_, edit.add_tracks, ctx);
    if (!resolved.ok()) {
      return Result<Sourced<Playlist>>::failure(resolved.error());
    }
    change.add_songs = std::move(resolved.value());
  }

  auto updated = store_->update(ref.entity_id, change);
  if (!updated.ok()) {
    return Result<Sourced<Playlist>>::failure(updated.error());
  }
  auto loaded = load_global(updated.value().id, ctx, false);
  if (!loaded.ok()) {
    return Result<Sourced<Playlist>>::failure(loaded.error());
  }
  return wrap(loaded.value(), loaded.value().ref);
}

Status PlaylistDirectoryImpl::refresh_playlists(const std::string &library_id,
                                                const CallContext &ctx) {
  (void)ctx;
  if (library_id.empty()) {
    if (store_ == nullptr) {
      return unsupported_playlist_status();
    }
    return store_->load();
  }
  return unsupported_playlist_status();
}

std::shared_ptr<IPlaylistDirectory>
make_playlist_directory(std::shared_ptr<LibraryRegistry> registry,
                        std::shared_ptr<playlist::IPlaylistStore> store,
                        std::shared_ptr<MediaRouter> media_router) {
  return std::make_shared<PlaylistDirectoryImpl>(
      std::move(registry), std::move(store), std::move(media_router));
}

} // namespace media_library