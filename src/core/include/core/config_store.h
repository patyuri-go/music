#ifndef CORE_CONFIG_STORE_H
#define CORE_CONFIG_STORE_H

#include "core/config.h"
#include "core/error.h"

#include <functional>
#include <memory>
#include <vector>

namespace config {

// 配置持久化接口。save() 只负责把快照交给实现；磁盘错误由实现异步记录，
// 不阻塞触发方。没有配置持久化器时，ConfigStore 返回 Unsupported。
class IConfigPersister {
public:
  virtual ~IConfigPersister() = default;

  virtual musicd::Status save(std::shared_ptr<const Config> config) = 0;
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
//   - playlist_cache() 返回当前节的副本，调用方修改副本不会影响已生效的配置；
//   - apply() 只替换这一节，校验规则：
//       playlist_ttl >= 0、track_ttl >= 0、workers >= 1、queue_capacity >= 1；
//     非法值返回 InvalidRequest，当前配置保持不变；
//   - 所有方法线程安全。
class IPlaylistConfig {
public:
  virtual ~IPlaylistConfig() = default;

  virtual PlaylistCacheConfig playlist_cache() const = 0;

  virtual musicd::Status apply(const PlaylistCacheConfig &next) = 0;
};

// 媒体库列表的节级视图。libraries 是整份配置里媒体库的唯一权威来源。
//
// 契约：
//   - libraries() 返回当前列表的副本；修改副本不影响已生效配置；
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

  virtual LibrariesConfig libraries() const = 0;

  virtual musicd::Status apply(const LibrariesConfig &next) = 0;
};

// 库优先级（library_priority）的节级视图。
//
// 契约：
//   - library_priority() 返回当前映射的副本；
//   - apply() 整份替换并先做全量校验，任一项非法返回 InvalidRequest 且
//     当前配置保持不变；
//   - 校验规则：aspect 必须是已知值（metadata / lyrics / stream / artwork /
//     search）；数字必须在 [0, 1000000]；库 id 必须存在于当前 libraries
//     配置（允许引用 disabled 的库）；空映射合法；
//   - apply() 只更新配置存储，不改变运行期优先级表（由观察回调同步）；
//   - 所有方法线程安全。
class ILibraryPriorityConfig {
public:
  virtual ~ILibraryPriorityConfig() = default;

  virtual LibraryPriorityMap library_priority() const = 0;

  virtual musicd::Status apply(const LibraryPriorityMap &next) = 0;
};

// 网易云库配置的节级视图。目标始终是当前唯一启用的 netease 库；没有启用
// 的网易云库时 get/update/save 统一返回 NotFound。
//
// 契约：
//   - get() 返回当前配置副本；
//   - update() 在锁内复制整份配置、应用回调、校验并原子替换。回调不得修改
//     id / enabled，否则返回 InvalidRequest；返回 true 表示有字段真的变化；
//   - update() 成功后同步重建该库的 options_json；
//   - save() 通过注入的 IConfigPersister 持久化当前快照；未注入时返回
//     Unsupported。save() 不自动调用，由需要持久化的调用方显式触发。
class INeteaseConfig {
public:
  virtual ~INeteaseConfig() = default;

  virtual musicd::Result<NeteaseConfig> get() const = 0;

  virtual musicd::Result<bool>
  update(std::function<void(NeteaseConfig &)> mutate) = 0;

  virtual musicd::Status save() const = 0;
};

// 内存配置存储的接口束。六个指针指向同一个底层实现，共享同一份快照；
// 调用方按需取用，不要假设它们各自独立。
//
// 实现类型对调用方不可见。store 自身不读写 config::get()；持久化通过注入
// 的 IConfigPersister 完成，适合作为运行期状态由组合根持有。
struct ConfigStore {
  std::shared_ptr<IConfigReader> reader;
  std::shared_ptr<IConfigWriter> writer;
  std::shared_ptr<IPlaylistConfig> playlist;
  std::shared_ptr<ILibrariesConfig> libraries;
  std::shared_ptr<ILibraryPriorityConfig> priority;
  std::shared_ptr<INeteaseConfig> netease;
};

// 配置变更观察回调：只在实际生效的 apply（含节级 apply / 网易云 update）
// 成功后调用，失败不调用；初始构造不调用。回调在存储锁之外执行，可以安全
// 地调用 snapshot()。
using ConfigObserver = std::function<void(const Config &)>;

// 创建内存配置存储。initial.libraries 必须非空，且 libraries /
// library_priority / playlist_cache 三节必须通过校验；否则抛
// std::invalid_argument。persister 可为空，此时 netease->save() 返回
// Unsupported；observer 可为空，表示不观察配置变化。
ConfigStore
make_config_store(Config initial,
                  std::shared_ptr<IConfigPersister> persister = nullptr,
                  ConfigObserver observer = {});

} // namespace config

#endif // CORE_CONFIG_STORE_H
