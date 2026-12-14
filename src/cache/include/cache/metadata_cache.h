#ifndef MEDIA_LIBRARY_METADATA_CACHE_H
#define MEDIA_LIBRARY_METADATA_CACHE_H

#include "core/error.h"
#include "core/task_pool.h"
#include "media/domain.h"

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace media_library {

// 调用方提供的稳定身份，例如 ns="track", id=to_string(track_ref)。
// 缓存内部会并入模型类型，因此同一个 key 用在 get_track/get_album 上不会
// 互相覆盖；ns/id 的具体命名由调用方约定。
struct MetadataCacheKey {
  std::string ns;
  std::string id;
};

// 单次查询的新鲜度策略。条目本身只记时间戳，不保存 TTL 快照，因此同一个 key
// 可以用不同配置查询。
struct MetadataCacheConfig {
  // 必须显式给出。<= 0 表示每次命中都视为过期并触发后台验证。
  std::chrono::milliseconds ttl;
  // false：完全绕过缓存，直接调用 fetch，不读、不写、不验证。
  bool enabled;

  explicit MetadataCacheConfig(std::chrono::milliseconds ttl,
                               bool enabled = true)
      : ttl(ttl), enabled(enabled) {}
};

struct MetadataCacheOptions {
  // 条目上限；0 表示不限制。超过上限时按 LRU 淘汰。
  std::size_t max_entries = 4096;
  // 为空时使用 std::chrono::steady_clock::now；测试可注入。
  std::function<std::chrono::steady_clock::time_point()> now;
};

using BatchFetch =
    std::function<Result<std::vector<TrackBatchItem>>(
        const std::vector<MetadataCacheKey> &)>;
using BatchRevalidate =
    std::function<Result<std::vector<TrackBatchItem>>(
        const std::vector<MetadataCacheKey> &, musicd::RequestCancel &)>;

// 读穿式元数据缓存。每个 get_* 的语义一致：
//   - 返回不可变快照；后台验证替换条目时，已经返回的快照仍然有效。
//   - config.enabled == false：完全绕过缓存，直接调用 fetch。
//   - 未命中：同步调用 fetch；成功则写入缓存并返回。
//   - 命中且 age < ttl：直接返回缓存值。
//   - 命中且过期（ttl <= 0 或 age >= ttl）：立即返回旧值，并尝试把
//     revalidate 投递到验证线程池；同一个 key 同时最多一个待验证任务。
//     revalidate 会收到验证任务自己的取消令牌，供上游请求协作退出。
//   - 验证成功替换缓存；失败保留旧值，后续过期命中可以再次投递。
//   - 线程池返回 QueueFull/Stopping：丢弃本次验证，仍然返回旧值。
//   - 验证任务带 generation；旧任务不能覆盖新写入的值。
//   - fetch 为空，或 enabled == true 时 revalidate 为空：返回 InvalidRequest。
//   - 实现必须线程安全，允许多个调用方并发查询。
class IMetadataCache {
public:
  virtual ~IMetadataCache() = default;

  virtual Result<std::shared_ptr<const Track>>
  get_track(const MetadataCacheKey &key, const MetadataCacheConfig &config,
            std::function<Result<Track>()> fetch,
            std::function<Result<Track>(musicd::RequestCancel &)> revalidate) = 0;

  // 批量读取曲目。外层 Result 只表达请求级失败；内层逐项表达该 key 的
  // 成功或失败，顺序与 keys 一一对应。实现必须一次分流 + 一次批量回源，
  // 不得退化成逐 key 调用 get_track。
  virtual Result<std::vector<TrackBatchItem>>
  get_tracks(const std::vector<MetadataCacheKey> &keys,
             const MetadataCacheConfig &config, BatchFetch batch_fetch,
             BatchRevalidate batch_revalidate) = 0;

  virtual Result<std::shared_ptr<const Album>>
  get_album(const MetadataCacheKey &key, const MetadataCacheConfig &config,
            std::function<Result<Album>()> fetch,
            std::function<Result<Album>(musicd::RequestCancel &)> revalidate) = 0;

  virtual Result<std::shared_ptr<const Artist>>
  get_artist(const MetadataCacheKey &key, const MetadataCacheConfig &config,
             std::function<Result<Artist>()> fetch,
             std::function<Result<Artist>(musicd::RequestCancel &)> revalidate) = 0;

  virtual Result<std::shared_ptr<const AlbumInfo>>
  get_album_info(const MetadataCacheKey &key,
                 const MetadataCacheConfig &config,
                 std::function<Result<AlbumInfo>()> fetch,
                 std::function<Result<AlbumInfo>(musicd::RequestCancel &)> revalidate) = 0;

  virtual Result<std::shared_ptr<const ArtistInfo>>
  get_artist_info(const MetadataCacheKey &key,
                  const MetadataCacheConfig &config,
                  std::function<Result<ArtistInfo>()> fetch,
                  std::function<Result<ArtistInfo>(musicd::RequestCancel &)> revalidate) = 0;

  virtual Result<std::shared_ptr<const Playlist>>
  get_playlist(const MetadataCacheKey &key,
               const MetadataCacheConfig &config,
               std::function<Result<Playlist>()> fetch,
               std::function<Result<Playlist>(musicd::RequestCancel &)> revalidate) = 0;

  // 删除所有 kind 下 ns/id 匹配的条目。用于写入后让后续读取重新取数；
  // 已投递的验证任务会因条目不存在或 generation 不匹配而丢弃。
  virtual void invalidate(const MetadataCacheKey &key) = 0;
};

// 创建缓存。validator_pool 由组合根注入，缓存自己不创建线程；为空返回
// nullptr。缓存只负责每个 key 的待验证去重，队列容量与 worker 数由池决定。
std::shared_ptr<IMetadataCache>
make_metadata_cache(std::shared_ptr<musicd::ITaskPool> validator_pool,
                    const MetadataCacheOptions &options = {});

} // namespace media_library

#endif // MEDIA_LIBRARY_METADATA_CACHE_H
