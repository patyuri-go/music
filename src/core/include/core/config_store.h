#ifndef CORE_CONFIG_STORE_H
#define CORE_CONFIG_STORE_H

#include "core/config.h"
#include "core/error.h"

#include <functional>
#include <memory>
#include <vector>

namespace config {

// 配置持久化接口。save() 只负责把快照交给实现；磁盘错误由实现异步记录，
// 不阻塞触发方。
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
//       type 非空；未知 type 条目静默忽略；
//       保留的 "local" 条目至少一个；id 非空且在整份列表内唯一；
//       display_name 非空；TTL >= 0；storage_host/port 合法；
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


// 内存配置存储的接口束。五个指针指向同一个底层实现，共享同一份快照；
// 调用方按需取用，不要假设它们各自独立。
//
// 实现类型对调用方不可见。store 自身不读写 config::get()；持久化由需要
// 写盘的调用方通过 IConfigPersister 触发。
struct ConfigStore {
  std::shared_ptr<IConfigReader> reader;
  std::shared_ptr<IConfigWriter> writer;
  std::shared_ptr<IPlaylistConfig> playlist;
  std::shared_ptr<ILibrariesConfig> libraries;
  std::shared_ptr<ILibraryPriorityConfig> priority;
};

using ConfigObserver = std::function<void(const Config &)>;

// 创建内存配置存储。initial.libraries 至少保留一个已知类型（local）库，
// 且 libraries / library_priority / playlist_cache 三节必须通过校验；
// 否则抛 std::invalid_argument。未知库类型会被静默忽略，指向已忽略库的
// library_priority 条目会被丢弃。persister 参数保留兼容，当前不再使用；
// observer 可为空，表示不观察配置变化。
ConfigStore
make_config_store(Config initial,
                  std::shared_ptr<IConfigPersister> persister = nullptr,
                  ConfigObserver observer = {});

} // namespace config

#endif // CORE_CONFIG_STORE_H
