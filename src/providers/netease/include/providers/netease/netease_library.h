#ifndef MEDIA_LIBRARY_NETEASE_LIBRARY_H
#define MEDIA_LIBRARY_NETEASE_LIBRARY_H

#include "providers/netease/api/client.h"
#include "providers/netease/api/transport.h"
#include "cache/cache_library.h"
#include "media/domain.h"
#include "core/error.h"
#include "media/library.h"
#include "media/registry.h"

#include <chrono>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

// 只前向声明，避免把 net 组件的公共头拉进本接口头。
namespace http_client {
class HttpTransport;
} // namespace http_client

namespace media_library {

class IMetadataCache;

// 网易云媒体库对象。
//
// 与本地库的关键差异：没有库内映射。entity_id 就是平台 ID 的十进制
// 文本（见 api/api-enhanced/ids.h），因此 internal_id_of 语义上不成立。
//
// 阶段分工：N1 落地身份/能力/健康；N2 打开只读目录、搜索与播放直链解析
// （播放解析提前到 N2，是为了不让 stream_resolve 变成「声明了但做不到」
// 的假承诺）；N4 补歌词与封面字节；N5 补歌单。
class NeteaseLibrary : public Library,
                       public CatalogReader,
                       public Searcher,
                       public InfoProvider,
                       public StreamResolver,
                       public LyricsProvider,
                       public ArtworkProvider,
                       public ArtworkBytes,
                       public PlaylistReader,
                       public PlaylistWriter,
                       public CacheLibraryAware,
                       public std::enable_shared_from_this<NeteaseLibrary> {
public:
  NeteaseLibrary(
      std::string library_id, std::string display_name,
      std::shared_ptr<api_enhanced::NeteaseClient> client,
      std::string uid = {}, std::shared_ptr<CacheLibrary> cache = nullptr,
      std::shared_ptr<IMetadataCache> metadata_cache = nullptr,
      std::chrono::milliseconds metadata_ttl = std::chrono::milliseconds{600000});

  // 必须在 make_shared 之后调用：内部要 shared_from_this 注册能力。
  void initialize();

  LibraryIdentity identity() const override;
  CapabilitySet capabilities() const override;
  void close() noexcept override;

  // CatalogReader
  Result<std::vector<TrackBatchItem>>
  get_tracks(const std::vector<TrackRef> &refs,
             const CallContext &ctx) override;
  Result<Album> get_album(const AlbumRef &ref,
                          const CallContext &ctx) override;
  Result<Artist> get_artist(const ArtistRef &ref,
                            const CallContext &ctx) override;

  // InfoProvider
  Result<AlbumInfo> get_album_info(const AlbumRef &ref,
                                   const CallContext &ctx) override;
  Result<ArtistInfo> get_artist_info(const SourceRef &ref,
                                     const CallContext &ctx) override;

  Result<Page<Track>> list_album_tracks(const AlbumRef &ref,
                                        const PageRequest &page,
                                        const CallContext &ctx) override;
  Result<Page<Album>> list_artist_albums(const ArtistRef &ref,
                                         const PageRequest &page,
                                         const CallContext &ctx) override;

  // Searcher
  Result<Page<SearchHit>> search(const SearchQuery &query,
                                 const CallContext &ctx) override;

  // StreamResolver：库内部构造并探测流，locator 不出库。
  Result<ResolvedStream> resolve_playback(const TrackRef &ref,
                                          StreamIntent intent,
                                          const CallContext &ctx) override;

  // N4：歌词（§9）与封面（§5）。
  Result<Lyrics> get_lyrics(const TrackRef &ref,
                            const CallContext &ctx) override;
  Result<ArtworkRef> get_artwork(const SourceRef &owner,
                                 const CallContext &ctx) override;

  // N5：歌单（§4.5）。tracks 只读，不回写 playlist 表。
  Result<Page<Playlist>> list_playlists(const PageRequest &page,
                                        const CallContext &ctx) override;
  Result<Playlist> get_playlist(const PlaylistRef &ref,
                                const CallContext &ctx) override;

  // PlaylistWriter
  Result<Playlist> create_playlist(const std::string &name,
                                   const std::string &description,
                                   const CallContext &ctx) override;
  Result<Playlist> rename_playlist(const PlaylistRef &ref,
                                   const std::string &name,
                                   const CallContext &ctx) override;
  Result<Playlist> update_description(const PlaylistRef &ref,
                                      const std::string &description,
                                      const CallContext &ctx) override;
  Status delete_playlist(const PlaylistRef &ref,
                         const CallContext &ctx) override;
  Result<Playlist> add_tracks(const PlaylistRef &ref,
                              const std::vector<TrackRef> &tracks,
                              std::optional<std::size_t> position,
                              const CallContext &ctx) override;
  Result<Playlist> remove_tracks(const PlaylistRef &ref,
                                 const std::vector<std::size_t> &indices,
                                 const CallContext &ctx) override;
  Result<Playlist> move_track(const PlaylistRef &ref, std::size_t from,
                              std::size_t to,
                              const CallContext &ctx) override;
  Result<Playlist> clear_playlist(const PlaylistRef &ref,
                                  const CallContext &ctx) override;

  // 封面字节出口：内部构造并探测远端 http 图片流，locator 不出库。
  Result<ResolvedStream> artwork_location(const ArtworkRef &ref,
                                          StreamIntent intent,
                                          const CallContext &ctx) override;

  void set_cache_library(std::shared_ptr<CacheLibrary> cache) override;

  // 探测一次登录状态并写入内部健康快照，供 media_runtime 作为注册初始健康。
  // 不抛异常：探测失败只是把库标成 Unavailable。
  void probe_health(const CallContext &ctx);

  HealthSnapshot health() const;

private:
  // 平台响应 → 领域对象。曲目只带自己的艺术家，不带专辑艺术家。
  Track track_from_song(const api_enhanced::NeteaseSong &song,
                        const CallContext &ctx) const;
  Album album_from_brief(const api_enhanced::NeteaseAlbumBrief &brief) const;
  Artist artist_from_brief(const api_enhanced::NeteaseArtist &brief) const;

  // 上游取数。缓存命中路径不调用；未命中/验证时由 fetch/revalidate 调用。
  Result<std::vector<TrackBatchItem>>
  fetch_tracks(const std::shared_ptr<api_enhanced::NeteaseClient> &client,
               const std::vector<std::int64_t> &ids,
               const CallContext &ctx) const;
  Result<Album>
  fetch_album(const std::shared_ptr<api_enhanced::NeteaseClient> &client,
              const AlbumRef &ref, const CallContext &ctx) const;
  Result<Artist>
  fetch_artist(const std::shared_ptr<api_enhanced::NeteaseClient> &client,
               const ArtistRef &ref, const CallContext &ctx) const;
  Result<AlbumInfo>
  fetch_album_info(const std::shared_ptr<api_enhanced::NeteaseClient> &client,
                   const AlbumRef &ref, const CallContext &ctx) const;
  Result<ArtistInfo>
  fetch_artist_info(const std::shared_ptr<api_enhanced::NeteaseClient> &client,
                    const SourceRef &ref, const CallContext &ctx) const;
  Result<Playlist>
  fetch_playlist(const std::shared_ptr<api_enhanced::NeteaseClient> &client,
                 const PlaylistRef &ref, const CallContext &ctx) const;

  // 写操作的公共校验/收尾。
  Result<std::shared_ptr<api_enhanced::NeteaseClient>>
  acquire_write_client() const;
  Result<std::int64_t> playlist_id_of(const PlaylistRef &ref) const;
  Result<Playlist> fetch_written_playlist(
      const std::shared_ptr<api_enhanced::NeteaseClient> &client,
      const PlaylistRef &ref, const CallContext &ctx,
      const std::string &operation) const;
  void invalidate_playlist_cache(const PlaylistRef &ref);

  // 登录态快照：只用于把 fee==1 翻译成 playable/restriction。


  // 按 owner 类型取封面 URL：专辑/艺术家一次请求，曲目走 song/detail。
  // 上游失败原样上报；没有封面（或实体不支持）返回 NotFound。
  Result<std::string> picture_url(const SourceRef &owner,
                                  const CallContext &ctx) const;

  std::string library_id_;
  std::string display_name_;
  std::shared_ptr<api_enhanced::NeteaseClient> client_;
  // 「我的歌单」需要的用户 id；留空则 list_playlists 明确报 InvalidRequest。
  std::string uid_;
  // 共享图片缓存；由 MediaRuntime 注入，可为空（不缓存）。
  std::shared_ptr<CacheLibrary> cache_library_;
  // 共享领域元数据缓存；为空或 ttl <= 0 时直接访问上游。
  std::shared_ptr<IMetadataCache> metadata_cache_;
  std::chrono::milliseconds metadata_ttl_;

  mutable std::mutex mutex_;
  // 写操作串行化：读改写/多请求补偿期间不允许另一个写操作插队。
  std::mutex write_mutex_;
  HealthSnapshot health_;

};

// 构造网易云库：建 transport + client，探测登录状态并落入初始健康。
// 只有 api_base 非法这类「配置错误」才返回 failure；api-enhanced 不可用
// 不是构造失败，而是把库标成 Unavailable 后照常注册。
//
// `http` 可注入一个一次性请求实现（测试用）；为空时按 transport.api_base
// 新建 http_client::Client。
Result<std::shared_ptr<NeteaseLibrary>>
make_netease_library(const std::string &library_id,
                     const std::string &display_name,
                     const api_enhanced::NeteaseTransportOptions &transport,
                     const api_enhanced::NeteaseClientOptions &client,
                     const std::string &uid = {},
                     std::shared_ptr<CacheLibrary> cache = nullptr,
                     std::shared_ptr<http_client::HttpTransport> http = nullptr,
                     std::shared_ptr<IMetadataCache> metadata_cache = nullptr);

} // namespace media_library

#endif // MEDIA_LIBRARY_NETEASE_LIBRARY_H
