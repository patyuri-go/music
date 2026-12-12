#ifndef CORE_CONFIG_STORE_H
#define CORE_CONFIG_STORE_H

#include "core/config.h"
#include "core/error.h"

#include <chrono>
#include <cstddef>
#include <memory>
#include <vector>

namespace config {

// 歌单领域模型缓存的运行参数。与 config::Config 中的其他节一样，它是
// 可被控制面整体替换的值对象；校验规则见 IPlaylistConfig::apply。
struct PlaylistCacheConfig {
  // 歌单成员列表的新鲜度；超过后先返回旧值，再由后台验证任务刷新。
  std::chrono::milliseconds playlist_ttl{3000};
  // 单曲领域模型的新鲜度；与歌单成员分别计时，互不牵连。
  std::chrono::milliseconds track_ttl{3000};
  // 后台验证线程数，至少为 1。
  std::size_t workers{2};
  // 后台验证队列容量，至少为 1；满时丢弃新任务，由下一次请求重投。
  std::size_t queue_capacity{1024};
};

// 配置读接口。
//
// 契约：
//   - snapshot() 返回调用时刻的不可变快照；调用方可以长期持有，实现不得
//     原地修改已经返回过的对象；
//   - 所有方法线程安全；
//   - 本接口不负责持久化，也不提供版本号；需要感知变化的调用方在请求或
//     任务边界重新取一次快照即可。
class IConfigReader {
public:
  virtual ~IConfigReader() = default;

  virtual std::shared_ptr<const Config> snapshot() const = 0;
};

// 配置写接口。
//
// 契约：
//   - apply() 先校验整份候选配置，校验通过后原子替换当前快照；失败返回
//     InvalidRequest，当前配置保持不变；
//   - 已经发出的快照不受后续 apply() 影响；
//   - 所有方法线程安全；
//   - 本接口不负责持久化；是否写回配置文件由调用方决定。
class IConfigWriter {
public:
  virtual ~IConfigWriter() = default;

  virtual musicd::Status apply(Config next) = 0;
};

// 歌单缓存配置的节级视图。
//
// 只暴露歌单缓存这一节，避免持有者读写整份 Config。同一个实现可以同时
// 实现 IConfigReader / IConfigWriter / IPlaylistConfig；调用方只依赖本接口。
//
// 契约：
//   - snapshot() 返回当前节的副本，调用方修改副本不会影响已生效的配置；
//   - apply() 只替换这一节，校验规则：
//       playlist_ttl >= 0、track_ttl >= 0、workers >= 1、queue_capacity >= 1；
//     非法值返回 InvalidRequest，当前配置保持不变；
//   - 所有方法线程安全。
class IPlaylistConfig {
public:
  virtual ~IPlaylistConfig() = default;

  virtual PlaylistCacheConfig snapshot() const = 0;

  virtual musicd::Status apply(const PlaylistCacheConfig &next) = 0;
};

// 媒体库列表的节级视图。libraries 是整份配置里媒体库的唯一权威来源。
//
// 契约：
//   - snapshot() 返回当前列表的副本；修改副本不影响已生效配置；
//   - apply() 整份替换并先做全量校验，任一项非法返回 InvalidRequest 且
//     当前配置保持不变；
//   - 校验规则：
//       type 非空且受支持（当前为 "local" / "netease"）；
//       id 非空且在整份列表内唯一；
//       至少一个库；
//       端口 1..65535、TTL >= 0、workers/queue >= 1；
//   - apply() 只更新配置存储，不重建注册表、不改变运行中的库实例；
//   - 所有方法线程安全。
class ILibrariesConfig {
public:
  virtual ~ILibrariesConfig() = default;

  virtual LibrariesConfig snapshot() const = 0;

  virtual musicd::Status apply(const LibrariesConfig &next) = 0;
};

// 库优先级（library_priority）的节级视图。
//
// 契约：
//   - snapshot() 返回当前列表的副本；
//   - apply() 整份替换并先做全量校验，任一项非法返回 InvalidRequest 且
//     当前配置保持不变；
//   - 校验规则：aspect 非空且不重复；library_ids 中的 id 必须存在于
//     当前 libraries 配置（允许引用 disabled 的库）；未知 aspect 允许；
//   - apply() 只更新配置存储，不调用 AspectPriority::set_order；
//   - 所有方法线程安全。
class ILibraryPriorityConfig {
public:
  virtual ~ILibraryPriorityConfig() = default;

  virtual std::vector<LibraryPriorityConfig> snapshot() const = 0;

  virtual musicd::Status
  apply(const std::vector<LibraryPriorityConfig> &next) = 0;
};

} // namespace config

#endif // CORE_CONFIG_STORE_H
