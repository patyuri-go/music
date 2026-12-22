#ifndef MEDIA_LIBRARY_LIBRARY_H
#define MEDIA_LIBRARY_LIBRARY_H

#include "media/domain.h"
#include "core/error.h"
#include "core/request_cancel.h"
#include "media/source_ref.h"
#include "media/stream_resolve.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <typeindex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace media_library {

// 一次调用携带的全部横切状态：取消/超时令牌与展示偏好。
// 令牌由 HTTP 入口创建，沿 Router → Library → Transport 一路共享。
struct CallContext {
  std::shared_ptr<RequestCancel> cancel;
  std::string locale;

  bool stopped() const { return cancel != nullptr && cancel->should_stop(); }

  std::optional<std::int64_t> deadline_ms() const {
    return cancel != nullptr ? cancel->deadline() : std::nullopt;
  }

  // 只在 stopped() 为真后调用；会先补一次惰性 deadline 判定。
  Error stop_error() const {
    if (cancel != nullptr) {
      cancel->should_stop();
      if (cancel->reason() == StopReason::Deadline) {
        Error error =
            Error::make(ErrorCode::Timeout, "request deadline exceeded");
        error.retryable = true;
        return error;
      }
    }
    return Error::make(ErrorCode::Cancelled, "client disconnected");
  }
};

struct LibraryIdentity {
  std::string library_id;
  std::string display_name;
  std::string platform;
};

// 跨 Lua 边界的枚举唯一数据源：X(枚举成员, 线上字符串)。
#define MEDIA_LIBRARY_CAPABILITY_ID_TABLE(X)                                 \
  X(CatalogRead, "catalog_read")                                             \
  X(CatalogList, "catalog_list")                                             \
  X(Search, "search")                                                        \
  X(StreamResolve, "stream_resolve")                                         \
  X(LyricsRead, "lyrics_read")                                               \
  X(ArtworkRead, "artwork_read")                                             \
  X(InfoRead, "info_read")                                                   \
  X(PlaylistRead, "playlist_read")                                           \
  X(PlaylistWrite, "playlist_write")                                         \
  X(FavoriteRead, "favorite_read")                                           \
  X(FavoriteWrite, "favorite_write")                                         \
  X(LibraryWrite, "library_write")                                           \
  X(Auth, "auth")

enum class CapabilityId {
#define MEDIA_LIBRARY_CAPABILITY_ID_ENUM_ENTRY(name, wire) name,
  MEDIA_LIBRARY_CAPABILITY_ID_TABLE(MEDIA_LIBRARY_CAPABILITY_ID_ENUM_ENTRY)
#undef MEDIA_LIBRARY_CAPABILITY_ID_ENUM_ENTRY
};

// 能力名。只在日志、指标与错误边界使用；内部判断一律用枚举。
constexpr std::string_view capability_name(CapabilityId id) noexcept {
  switch (id) {
#define MEDIA_LIBRARY_CAPABILITY_ID_NAME_CASE(name, wire)                    \
  case CapabilityId::name:                                                   \
    return wire;
    MEDIA_LIBRARY_CAPABILITY_ID_TABLE(MEDIA_LIBRARY_CAPABILITY_ID_NAME_CASE)
#undef MEDIA_LIBRARY_CAPABILITY_ID_NAME_CASE
  }
  return "unknown";
}

inline std::optional<CapabilityId>
parse_capability(std::string_view text) noexcept {
#define MEDIA_LIBRARY_CAPABILITY_ID_PARSE_CASE(name, wire)                   \
  if (text == wire) {                                                        \
    return CapabilityId::name;                                               \
  }
  MEDIA_LIBRARY_CAPABILITY_ID_TABLE(MEDIA_LIBRARY_CAPABILITY_ID_PARSE_CASE)
#undef MEDIA_LIBRARY_CAPABILITY_ID_PARSE_CASE
  return std::nullopt;
}

struct CapabilityState {
  CapabilityId id = CapabilityId::CatalogRead;
  bool supported = false;
  bool available = false;
  std::optional<ErrorCode> reason;
  std::string detail;
};

struct CapabilitySet {
  std::vector<CapabilityState> items;

  std::optional<std::reference_wrapper<const CapabilityState>>
  find(CapabilityId id) const noexcept {
    for (const auto &item : items) {
      if (item.id == id) {
        return std::cref(item);
      }
    }
    return std::nullopt;
  }

  bool supports(CapabilityId id) const noexcept {
    const auto item = find(id);
    return item.has_value() && item->get().supported;
  }

  bool available(CapabilityId id) const noexcept {
    const auto item = find(id);
    return item.has_value() && item->get().supported && item->get().available;
  }
};

class CatalogReader {
public:
  virtual ~CatalogReader() = default;

  // 批量读取曲目。refs 必须同属本库；外层 Result 只表达请求级失败，
  // 内层逐项表达每首曲目的成功或失败，返回顺序与 refs 一一对应。
  // 重复 ref 合法，实现应保留重复位置。
  virtual Result<std::vector<TrackBatchItem>>
  get_tracks(const std::vector<TrackRef> &refs, const CallContext &ctx) = 0;

  // 单曲便捷入口：内部包装成单元素批量，保持既有调用方不变。
  Result<Track> get_track(const TrackRef &ref, const CallContext &ctx) {
    auto batch = get_tracks(std::vector<TrackRef>{ref}, ctx);
    if (!batch.ok()) {
      return Result<Track>::failure(batch.error());
    }
    if (batch.value().size() != 1) {
      return Result<Track>::failure(Error::make(
          ErrorCode::Internal, "catalog batch returned wrong item count"));
    }
    return batch.value().front();
  }

  virtual Result<Album> get_album(const AlbumRef &ref,
                                  const CallContext &ctx) = 0;
  virtual Result<Artist> get_artist(const ArtistRef &ref,
                                    const CallContext &ctx) = 0;
  virtual Result<Page<Track>> list_album_tracks(const AlbumRef &ref,
                                                const PageRequest &page,
                                                const CallContext &ctx) = 0;
  virtual Result<Page<Album>> list_artist_albums(const ArtistRef &ref,
                                                 const PageRequest &page,
                                                 const CallContext &ctx) = 0;

};

// 全库列举。远端库永远不允许全量扫描，因此远端实现不该继承本接口；
// 聚合层只对「继承了本接口」的库做归并。
class CatalogLister {
public:
  virtual ~CatalogLister() = default;
  virtual Result<Page<Track>> list_tracks(const PageRequest &page,
                                          const CallContext &ctx) = 0;
  virtual Result<Page<Album>> list_albums(const PageRequest &page,
                                          const CallContext &ctx) = 0;
  virtual Result<Page<Artist>> list_artists(const PageRequest &page,
                                            const CallContext &ctx) = 0;
  // 「最近添加」是排序语义而非过滤语义，单独成方法，避免聚合层自己拼排序。
  virtual Result<Page<Track>> list_recent(const PageRequest &page,
                                          const CallContext &ctx) = 0;
};

class Searcher {
public:
  virtual ~Searcher() = default;
  virtual Result<Page<SearchHit>> search(const SearchQuery &query,
                                         const CallContext &ctx) = 0;
};

// 补充信息能力：与主实体查询分开，列表页不请求简介。
class InfoProvider {
public:
  virtual ~InfoProvider() = default;
  virtual Result<AlbumInfo> get_album_info(const AlbumRef &ref,
                                           const CallContext &ctx) = 0;
  virtual Result<ArtistInfo> get_artist_info(const SourceRef &ref,
                                             const CallContext &ctx) = 0;
};

class StreamResolver {
public:
  virtual ~StreamResolver() = default;

  // 库自己构造并探测流；MetadataOnly 不探测，stream 为空。
  virtual Result<ResolvedStream>
  resolve_playback(const TrackRef &ref, StreamIntent intent,
                   const CallContext &ctx) = 0;
};

class LyricsProvider {
public:
  virtual ~LyricsProvider() = default;
  virtual Result<Lyrics> get_lyrics(const TrackRef &ref,
                                    const CallContext &ctx) = 0;
};

class ArtworkProvider {
public:
  virtual ~ArtworkProvider() = default;
  virtual Result<ArtworkRef> get_artwork(const SourceRef &owner,
                                         const CallContext &ctx) = 0;
};

class PlaylistReader {
public:
  virtual ~PlaylistReader() = default;
  virtual Result<Page<Playlist>> list_playlists(const PageRequest &page,
                                                const CallContext &ctx) = 0;
  virtual Result<Playlist> get_playlist(const PlaylistRef &ref,
                                        const CallContext &ctx) = 0;
};

// 可选能力：媒体库方写歌单。
//
// 与 PlaylistReader 对称：管理器持有 ref 的 library_id，找到该库后把写请求
// 原样转发。所有方法只作用于一个歌单，不提供跨库事务或跨库合并。
// 返回的 Playlist 是写入后的完整快照，origin 由管理器补，不由能力实现填。
class PlaylistWriter {
public:
  virtual ~PlaylistWriter() = default;

  virtual Result<Playlist> create_playlist(const std::string &name,
                                           const std::string &description,
                                           const CallContext &ctx) = 0;
  virtual Result<Playlist> rename_playlist(const PlaylistRef &ref,
                                           const std::string &name,
                                           const CallContext &ctx) = 0;
  virtual Result<Playlist>
  update_description(const PlaylistRef &ref, const std::string &description,
                     const CallContext &ctx) = 0;
  virtual Status delete_playlist(const PlaylistRef &ref,
                                 const CallContext &ctx) = 0;

  // position 为空表示追加到末尾；超出当前长度按末尾处理。
  virtual Result<Playlist>
  add_tracks(const PlaylistRef &ref, const std::vector<TrackRef> &tracks,
             std::optional<std::size_t> position,
             const CallContext &ctx) = 0;

  // indices 按升序解释；任一越界则整次调用失败，不产生部分修改。
  virtual Result<Playlist>
  remove_tracks(const PlaylistRef &ref,
                const std::vector<std::size_t> &indices,
                const CallContext &ctx) = 0;

  // from/to 都是当前曲目下标；移动后其余曲目相对顺序不变。
  virtual Result<Playlist> move_track(const PlaylistRef &ref,
                                      std::size_t from, std::size_t to,
                                      const CallContext &ctx) = 0;
  virtual Result<Playlist> clear_playlist(const PlaylistRef &ref,
                                          const CallContext &ctx) = 0;
};

// 显式三态：未出现 / 设置为某值 / 显式清空。
// PATCH 语义下，Unset 表示保持原值；Clear 只对可清空字段合法。
template <typename T> struct Patch {
  enum class State { Unset, Set, Clear };

  State state = State::Unset;
  T value{};

  static Patch set(T v) {
    Patch patch;
    patch.state = State::Set;
    patch.value = std::move(v);
    return patch;
  }

  static Patch clear() {
    Patch patch;
    patch.state = State::Clear;
    return patch;
  }

  bool is_unset() const { return state == State::Unset; }
  bool is_set() const { return state == State::Set; }
  bool is_clear() const { return state == State::Clear; }
};

// 创建曲目：storage_entity_id 与 title 必填；storage_entity_id 创建后不可改。
//
// 音频技术信息与扫描结果一致直接落库：duration_ms/bitrate(kbps)/sample_rate/
// channels/format/size_bytes。C++ 侧缺省为 0/空串以保持兼容；插件层（host.library）
// 要求调用方必须提供这些字段。
struct TrackCreate {
  std::string storage_entity_id;
  std::string title;
  std::optional<int> track_no;
  std::optional<int> disc_no;
  std::vector<ArtistRef> artists;
  std::optional<AlbumRef> album;
  std::int64_t duration_ms = 0;
  int bitrate = 0;
  int sample_rate = 0;
  int channels = 0;
  std::string format;
  std::int64_t size_bytes = 0;
};

struct TrackPatch {
  Patch<std::string> title; // 只接受 Set；Clear 返回 invalid_request
  Patch<int> track_no;
  Patch<int> disc_no;
  // Set 时整体替换并保留顺序；空列表或 Clear 表示清空。
  Patch<std::vector<ArtistRef>> artists;
  Patch<AlbumRef> album;
};

struct TrackUpdate {
  TrackRef ref;
  TrackPatch patch;
};

// 创建专辑：title 必填；album_artists 顺序即写入顺序。
struct AlbumCreate {
  std::string title;
  std::optional<int> year;
  std::vector<AlbumArtistRef> album_artists;
  std::optional<std::string> artwork_storage_entity_id;
};

struct AlbumPatch {
  Patch<std::string> title; // 只接受 Set；Clear 返回 invalid_request
  Patch<int> year;
  // Set 时整体替换并保留顺序；空列表或 Clear 表示清空。
  Patch<std::vector<AlbumArtistRef>> album_artists;
  Patch<std::string> artwork_storage_entity_id;
};

struct AlbumUpdate {
  AlbumRef ref;
  AlbumPatch patch;
};

// 创建艺术家：name 必填。
struct ArtistCreate {
  std::string name;
  std::optional<std::string> sort_name;
};

struct ArtistPatch {
  Patch<std::string> name;      // 只接受 Set；Clear 返回 invalid_request
  Patch<std::string> sort_name; // Set / Clear
};

struct ArtistUpdate {
  ArtistRef ref;
  ArtistPatch patch;
};

struct TrackLyricsUpdate {
  TrackRef ref;
  std::optional<std::string> text; // nullopt 或空串表示清空歌词
};

// 可选能力：本地媒体库写实体（创建 / 更新 / 删除）。
//
// 写操作按实体类型分批，一次调用只处理一种实体；整批全成功或全失败，
// 任一项失败则不产生任何修改并返回单个错误。输入顺序保留，空批次为合法
// 空操作。同一批 update/delete 中出现重复 ref 视为请求不合法。关联实体
// 只通过 SourceRef 引用本批开始前已存在的对象，不按名称自动创建。
// 创建/更新返回写入后的完整实体快照，顺序与输入一一对应。
class LibraryWriter {
public:
  virtual ~LibraryWriter() = default;

  virtual Result<std::vector<Track>>
  create_tracks(const std::vector<TrackCreate> &inputs,
                const CallContext &ctx) = 0;
  virtual Result<std::vector<Track>>
  update_tracks(const std::vector<TrackUpdate> &inputs,
                const CallContext &ctx) = 0;
  virtual Status delete_tracks(const std::vector<TrackRef> &refs,
                               const CallContext &ctx) = 0;

  virtual Result<std::vector<Album>>
  create_albums(const std::vector<AlbumCreate> &inputs,
                const CallContext &ctx) = 0;
  virtual Result<std::vector<Album>>
  update_albums(const std::vector<AlbumUpdate> &inputs,
                const CallContext &ctx) = 0;
  virtual Status delete_albums(const std::vector<AlbumRef> &refs,
                               const CallContext &ctx) = 0;

  virtual Result<std::vector<Artist>>
  create_artists(const std::vector<ArtistCreate> &inputs,
                 const CallContext &ctx) = 0;
  virtual Result<std::vector<Artist>>
  update_artists(const std::vector<ArtistUpdate> &inputs,
                 const CallContext &ctx) = 0;
  virtual Status delete_artists(const std::vector<ArtistRef> &refs,
                                const CallContext &ctx) = 0;

  virtual Result<std::vector<Track>>
  set_track_lyrics(const std::vector<TrackLyricsUpdate> &inputs,
                   const CallContext &ctx) = 0;
};

// 可选能力：把封面描述变成字节流。
//
// ArtworkProvider 只返回 ArtworkRef（描述），不含字节；ArtworkBytes 负责
// 解析出 ResolvedStream（元数据 + 按 intent 打开的流）。
class ArtworkBytes {
public:
  virtual ~ArtworkBytes() = default;
  virtual Result<ResolvedStream>
  artwork_location(const ArtworkRef &ref, StreamIntent intent,
                   const CallContext &ctx) = 0;
};

class Library {
public:
  virtual ~Library() = default;

  virtual LibraryIdentity identity() const = 0;
  virtual CapabilitySet capabilities() const = 0;
  virtual void close() noexcept = 0;

  template <typename T>
  std::optional<std::reference_wrapper<T>> capability() noexcept {
    return lookup_capability<T>();
  }

  template <typename T>
  std::optional<std::reference_wrapper<const T>> capability() const noexcept {
    return lookup_capability<const T>();
  }

protected:
  template <typename T> void register_capability(std::shared_ptr<T> capability) {
    capabilities_[std::type_index(typeid(T))] = std::move(capability);
  }

private:
  template <typename T>
  std::optional<std::reference_wrapper<T>> lookup_capability() const noexcept {
    const auto it = capabilities_.find(std::type_index(typeid(T)));
    if (it == capabilities_.end()) {
      return std::nullopt;
    }
    return std::ref(*std::static_pointer_cast<T>(it->second));
  }

  std::unordered_map<std::type_index, std::shared_ptr<void>> capabilities_;
};

} // namespace media_library

#endif // MEDIA_LIBRARY_LIBRARY_H
