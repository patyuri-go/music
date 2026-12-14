#ifndef MEDIA_LIBRARY_ROUTER_H
#define MEDIA_LIBRARY_ROUTER_H

#include "media/domain.h"
#include "routing/entity_link.h"
#include "core/error.h"
#include "media/library.h"
#include "media/registry.h"
#include "media/source_ref.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace media_library {

// 5.3.5 来源状态。
enum class SourceState {
  Ok,
  Partial,
  Unavailable,
  Unauthenticated,
  RateLimited,
  Timeout,
  Unsupported,
  // 聚合分页已凑满本页，该库排在当前前缀之后，本次没有查询。
  Skipped
};

std::string_view source_state_name(SourceState state) noexcept;
SourceState source_state_from(ErrorCode code) noexcept;

struct SourceStatus {
  std::string library_id;
  SourceState state = SourceState::Ok;
  std::optional<Error> error;
  int item_count = 0;
  std::int64_t elapsed_ms = 0;
};

// 5.3.9 聚合优先级：多个库的结果集怎么分层、怎么排、怎么消费。
// 与 5.3.3 的方面优先级是两套独立配置，不要混用。
class AggregatePriority {
public:
  virtual ~AggregatePriority() = default;

  virtual std::vector<std::string> order() const = 0;
  virtual Status set_order(std::vector<std::string> library_ids) = 0;
  virtual std::uint64_t revision() const = 0;
};

std::shared_ptr<AggregatePriority> make_memory_aggregate_priority();

// 一次多源尝试的记录（5.3.3「记录来源与回退原因」）。
struct AspectAttempt {
  std::string library_id;
  bool ok = false;
  std::optional<ErrorCode> error;
  std::int64_t elapsed_ms = 0;
};

// 多源路由的结果。source 是实际提供数据的库，substituted 表示
// 实际来源与调用方给出的 SourceRef 不同（即发生了换源）。
// 对外形态（Sourced<T> / Origin）见 5.4，本节只到这一层。
template <typename T> struct AspectResult {
  T value{};
  SourceRef source;
  bool substituted = false;
  std::vector<AspectAttempt> attempts;
};

template <typename T> struct AggregatedPage {
  std::vector<T> items;
  std::optional<std::string> next_cursor;
  bool has_more = false;
  std::vector<SourceStatus> sources;
};

class AspectRouter {
public:
  virtual ~AspectRouter() = default;

  // 只选 SourceRef，不取数据（5.3.12）。
  virtual Result<SourceRef> resolve(const SourceRef &ref, Aspect aspect,
                                    const CallContext &ctx) const = 0;
};

class AggregateRouter {
public:
  virtual ~AggregateRouter() = default;

  virtual Result<AggregatedPage<SearchHit>>
  search(const SearchQuery &query, const CallContext &ctx) = 0;
};

// 路由层门面。同时承担 5.3.2 单源、5.3.3 多源、5.3.4 聚合三种模式。
class Router final : public AspectRouter, public AggregateRouter {
public:
  Router(std::shared_ptr<LibraryRegistry> registry,
         std::shared_ptr<EntityLinkResolver> links,
         std::shared_ptr<AspectPriority> aspect_priority,
         std::shared_ptr<AggregatePriority> aggregate_priority);
  ~Router() override = default;

  // ---- 5.3.2 单源路由 ---------------------------------------------------
  // 调用方已指定 library_id；不做任何选择、不读任何优先级、不回退。
  Result<Track> get_track(const TrackRef &ref, const CallContext &ctx);
  // 批量读取。按 library_id 分组，每组一次 CatalogRead lease；返回与输入
  // 等长同序，组级失败只标该组曲目，请求级取消返回外层失败。
  Result<std::vector<TrackBatchItem>>
  get_tracks(const std::vector<TrackRef> &refs, const CallContext &ctx);
  Result<Album> get_album(const AlbumRef &ref, const CallContext &ctx);
  Result<Artist> get_artist(const ArtistRef &ref, const CallContext &ctx);
  Result<Playlist> get_playlist(const PlaylistRef &ref,
                                const CallContext &ctx);
  Result<Page<Track>> list_album_tracks(const AlbumRef &ref,
                                        const PageRequest &page,
                                        const CallContext &ctx);
  Result<Page<Album>> list_artist_albums(const ArtistRef &ref,
                                         const PageRequest &page,
                                         const CallContext &ctx);
  // 库内歌单列表：库由 library_id 显式指定，不做任何选择。
  Result<Page<Playlist>> list_playlists(const std::string &library_id,
                                        const PageRequest &page,
                                        const CallContext &ctx);

  // 单源搜索：命中 0 条就是 0 条，绝不从其他库补（5.3.2）。
  Result<Page<SearchHit>> search_in(const std::string &library_id,
                                    const SearchQuery &query,
                                    const CallContext &ctx);

  // ---- 5.3.3 多源路由 ---------------------------------------------------
  Result<SourceRef> resolve(const SourceRef &ref, Aspect aspect,
                            const CallContext &ctx) const override;

  // 多源执行：按方面优先级选源、执行、失败按同一顺序回退。
  Result<AspectResult<Track>> resolve_track(const TrackRef &ref,
                                            const CallContext &ctx);
  Result<AspectResult<Lyrics>> resolve_lyrics(const TrackRef &ref,
                                              const CallContext &ctx);
  // 返回元数据 +（按 intent）已探测的字节流。
  Result<AspectResult<ResolvedStream>>
  resolve_playback(const TrackRef &ref, StreamIntent intent,
                   const CallContext &ctx);
  Result<AspectResult<ArtworkRef>> resolve_artwork(const SourceRef &owner,
                                                   const CallContext &ctx);
  // 与 resolve_playback 对称：把封面描述和字节位置放在同一个候选循环里，
  // 任一库失败都能按方面优先级回退。ref 的 owner 决定候选，其余字段
  // （kind、尺寸）逐候选透传，只替换 owner。
  Result<AspectResult<ResolvedStream>>
  resolve_artwork_source(const ArtworkRef &ref, StreamIntent intent,
                         const CallContext &ctx);
  // 单源：只在 owner 指明的库（或显式 library_id）执行一次，不查链接、
  // 不读方面优先级、不回退。owner 的实体字段原样传给库。
  Result<AspectResult<ResolvedStream>>
  resolve_stream_in(const SourceRef &owner, Aspect aspect, StreamIntent intent,
                    const CallContext &ctx,
                    std::optional<std::string> library_id = std::nullopt);
  Result<AspectResult<AlbumInfo>> resolve_album_info(const AlbumRef &ref,
                                                     const CallContext &ctx);
  Result<AspectResult<ArtistInfo>> resolve_artist_info(const SourceRef &ref,
                                                       const CallContext &ctx);

  // ---- 5.3.4 多源聚合 ---------------------------------------------------
  // 支持 PageRequest::offset（每次从聚合流头部重放并跳过）与 next_cursor
  // （游标只编码聚合 offset，服务端不保留会话）。同层内保持各库返回的
  // 自然顺序，不再按 title 重排。
  Result<AggregatedPage<SearchHit>> search(const SearchQuery &query,
                                           const CallContext &ctx) override;

  // 返回该方面在该链接下的最终有序库列表（诊断与测试用）。
  std::vector<std::string> order_of(const SourceRef &ref,
                                    Aspect aspect) const;

private:
  // 多源候选：硬过滤 + 按方面优先级排序。空表示没有可用候选。
  // 返回完整 SourceRef，因为选定库之后还要用该库自己的引用去取数据。
  std::vector<SourceRef> candidates_for(const SourceRef &ref, Aspect aspect,
                                        const CallContext &ctx) const;

  // 单次多源执行：按顺序尝试，按回退规则决定是否继续。
  template <typename T, typename Executor>
  Result<AspectResult<T>> run_aspect(const SourceRef &ref, Aspect aspect,
                                     const CallContext &ctx,
                                     Executor &&executor);

  // run_aspect 的候选循环本体：调用方已经给出候选序列。
  template <typename T, typename Executor>
  Result<AspectResult<T>>
  run_candidates(const SourceRef &requested,
                 const std::vector<SourceRef> &candidates, Aspect aspect,
                 const CallContext &ctx, Executor &&executor);

  // 取最优多源执行：遍历全部候选，用 better 选出最佳值；质量相同时保留
  // 先出现的候选（候选顺序即优先级）。
  template <typename T, typename Executor, typename Better>
  Result<AspectResult<T>> run_aspect_best(const SourceRef &ref, Aspect aspect,
                                          const CallContext &ctx,
                                          Executor &&executor, Better &&better);

  std::int64_t now_ms() const;
  static bool should_fall_back(ErrorCode code) noexcept;

  std::shared_ptr<LibraryRegistry> registry_;
  std::shared_ptr<EntityLinkResolver> links_;
  std::shared_ptr<AspectPriority> aspect_priority_;
  std::shared_ptr<AggregatePriority> aggregate_priority_;
};

std::shared_ptr<Router>
make_router(std::shared_ptr<LibraryRegistry> registry,
            std::shared_ptr<EntityLinkResolver> links,
            std::shared_ptr<AspectPriority> aspect_priority,
            std::shared_ptr<AggregatePriority> aggregate_priority);

// 内建兜底顺序（三级回落的第 3 级）：本地库优先，其余按注册项 priority。
std::shared_ptr<BuiltinOrderSource>
make_registry_builtin_order(std::shared_ptr<LibraryRegistry> registry);

} // namespace media_library

#endif // MEDIA_LIBRARY_ROUTER_H
