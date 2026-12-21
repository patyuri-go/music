#ifndef MEDIA_LIBRARY_LOCAL_LIBRARY_H
#define MEDIA_LIBRARY_LOCAL_LIBRARY_H

#include "media/domain.h"
#include "cache/cache_library.h"
#include "media/library.h"
#include "media/snapshot.h"
#include "storage/storage_reader.h"

#include "db/database.h"
#include "db/session.h"

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace media_library {

class IMetadataCache;

// 把现有本地数据库、文件存储和歌词/封面读取封装成一个 Library 对象。
// 不写 HTTP，不返回平台 DTO，不传音频字节。
class LocalLibrary : public Library,
                     public CatalogReader,
                     public CatalogLister,
                     public Searcher,
                     public StreamResolver,
                     public LyricsProvider,
                     public ArtworkProvider,
                     public ArtworkBytes,
                     public LibraryWriter,
                     public CacheLibraryAware,
                     public std::enable_shared_from_this<LocalLibrary> {
public:
  using SessionProvider = std::function<db::Session &()>;

  LocalLibrary(std::string library_id, std::string display_name,
               SessionProvider session_provider,
               std::shared_ptr<CacheLibrary> cache = nullptr,
               std::shared_ptr<IMetadataCache> metadata_cache = nullptr,
               std::chrono::milliseconds metadata_ttl =
                   std::chrono::milliseconds{600000},
               std::shared_ptr<storage::IStorageReader> storage = nullptr);

  // 必须在 make_shared 之后调用：注册能力接口。
  void initialize();

  LibraryIdentity identity() const override;
  CapabilitySet capabilities() const override;
  void close() noexcept override;

  // 全库列举（门面的聚合列表只用它，不再让门面遍历库）。
  Result<Page<Track>> list_tracks(const PageRequest &page,
                                  const CallContext &ctx) override;
  Result<Page<Album>> list_albums(const PageRequest &page,
                                  const CallContext &ctx) override;
  Result<Page<Artist>> list_artists(const PageRequest &page,
                                    const CallContext &ctx) override;
  Result<Page<Track>> list_recent(const PageRequest &page,
                                  const CallContext &ctx) override;

  Result<std::vector<TrackBatchItem>>
  get_tracks(const std::vector<TrackRef> &refs,
             const CallContext &ctx) override;
  Result<Album> get_album(const AlbumRef &ref,
                          const CallContext &ctx) override;
  Result<Artist> get_artist(const ArtistRef &ref,
                            const CallContext &ctx) override;

  Result<Page<Track>> list_album_tracks(const AlbumRef &ref,
                                        const PageRequest &page,
                                        const CallContext &ctx) override;
  Result<Page<Album>> list_artist_albums(const ArtistRef &ref,
                                         const PageRequest &page,
                                         const CallContext &ctx) override;

  Result<Page<SearchHit>> search(const SearchQuery &query,
                                 const CallContext &ctx) override;

  Result<ResolvedStream> resolve_playback(const TrackRef &ref,
                                          StreamIntent intent,
                                          const CallContext &ctx) override;

  Result<Lyrics> get_lyrics(const TrackRef &ref,
                            const CallContext &ctx) override;

  Result<ArtworkRef> get_artwork(const SourceRef &owner,
                                 const CallContext &ctx) override;

  // 把封面描述变成元数据 +（按 intent）已探测的字节流（ArtworkService 消费）。
  // locator / cache 路径都留在库内部，不出进程。
  Result<ResolvedStream> artwork_location(const ArtworkRef &ref,
                                          StreamIntent intent,
                                          const CallContext &ctx) override;

  Result<std::vector<Track>>
  create_tracks(const std::vector<TrackCreate> &inputs,
                const CallContext &ctx) override;
  Result<std::vector<Track>>
  update_tracks(const std::vector<TrackUpdate> &inputs,
                const CallContext &ctx) override;
  Status delete_tracks(const std::vector<TrackRef> &refs,
                       const CallContext &ctx) override;

  Result<std::vector<Album>>
  create_albums(const std::vector<AlbumCreate> &inputs,
                const CallContext &ctx) override;
  Result<std::vector<Album>>
  update_albums(const std::vector<AlbumUpdate> &inputs,
                const CallContext &ctx) override;
  Status delete_albums(const std::vector<AlbumRef> &refs,
                       const CallContext &ctx) override;

  Result<std::vector<Artist>>
  create_artists(const std::vector<ArtistCreate> &inputs,
                 const CallContext &ctx) override;
  Result<std::vector<Artist>>
  update_artists(const std::vector<ArtistUpdate> &inputs,
                 const CallContext &ctx) override;
  Status delete_artists(const std::vector<ArtistRef> &refs,
                        const CallContext &ctx) override;

  Result<std::vector<Track>>
  set_track_lyrics(const std::vector<TrackLyricsUpdate> &inputs,
                   const CallContext &ctx) override;

  void set_cache_library(std::shared_ptr<CacheLibrary> cache) override;

  // 当前 Jellyfin 兼容 id 直接编码库内部 id；过渡期用它换成 SourceRef。
  std::optional<SourceRef> ref_for_compat(EntityType type, int internal_id);

  SourceRef ref_for(EntityType type, int internal_id);

  // 兼容层把 SourceRef 映射成对外 ID 时需要反查库内部 ID。
  std::optional<int> internal_id_of(const SourceRef &ref) const;

  // 本地行 id -> 云端实体 id（UUID）。未回填时返回 nullopt。
  std::optional<std::string> entity_id_of(EntityType type,
                                          int internal_id) const;

  // 封面内容的实体 id（album.entity_id）；未回填返回 nullopt。
  std::optional<std::string> artwork_entity_id(const SourceRef &owner) const;

  // 一次性读出全库目录快照，供浏览列表和筛选选项使用。
  // 返回领域模型，不暴露数据库行结构。
  CatalogSnapshot snapshot();

  // 旧版 /api 响应需要的传输细节（路径、mtime、内部 ID）。
  // 只供兼容门面拼装 JSON；领域模型不携带这些字段。
  std::optional<TrackTransport> track_transport(int internal_id) const;

private:
  Track build_track(const repo::Track &row);
  Album build_album(const repo::Album &row);
  Artist build_artist(const repo::Artist &row);
  // 批量装配：行已由一条 SQL 取回，这里只按 id 集合补关联数据。
  // 单条路径仍走 build_track/build_album/build_artist。
  std::vector<Track> build_tracks(const std::vector<repo::Track> &rows);
  std::vector<Album> build_albums(const std::vector<repo::Album> &rows);
  std::vector<Artist> build_artists(const std::vector<repo::Artist> &rows);
  Result<Track> fetch_track(const TrackRef &ref, const CallContext &ctx);
  // 带元数据缓存的单曲读取；批量入口逐项复用它。
  Result<Track> load_track(const TrackRef &ref, const CallContext &ctx);
  Result<Album> fetch_album(const AlbumRef &ref, const CallContext &ctx);
  Result<Artist> fetch_artist(const ArtistRef &ref, const CallContext &ctx);
  // 写路径辅助。
  Error make_error(ErrorCode code, std::string message) const;
  Error map_db_error(const db::Error &error, const char *context) const;
  int ensure_writer_root();
  std::string writer_artist_key(const std::vector<int> &artist_ids) const;
  void invalidate_entity(const char *ns, const SourceRef &ref);
  void invalidate_track(int id);
  void invalidate_album(int id);
  void invalidate_artist(int id);
  std::vector<std::string> genres_of(int track_id) const;
  std::optional<repo::Album> album_of(const repo::Track &row) const;
  // 封面来源：专辑的云端实体 ID。
  struct CoverSource {
    std::string entity_id;
  };
  CoverSource cover_source_of(const SourceRef &owner) const;
  std::string library_id_;
  std::string display_name_;
  SessionProvider session_provider_;
  // 共享图片缓存；由 MediaRuntime 注入，可为空（不缓存）。
  std::shared_ptr<CacheLibrary> cache_library_;
  // 后端存储桥；由 MediaRuntime 注入。为空时只提供元数据。
  std::shared_ptr<storage::IStorageReader> storage_;
  // 共享领域元数据缓存；由 MediaRuntime 注入，可为空（直接读库）。
  std::shared_ptr<IMetadataCache> metadata_cache_;
  std::chrono::milliseconds metadata_ttl_{600000};
  // 每次取当前线程的主库会话；不能缓存引用，session 是 thread_local。
  db::Session &db() const;
};

} // namespace media_library

#endif // MEDIA_LIBRARY_LOCAL_LIBRARY_H
