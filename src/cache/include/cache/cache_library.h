#ifndef MEDIA_LIBRARY_CACHE_LIBRARY_H
#define MEDIA_LIBRARY_CACHE_LIBRARY_H

#include "cache/cache_descriptor.h"
#include "cache/cache_object.h"

#include <cstddef>
#include "core/error.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

namespace media_library {

enum class Overwrite { No, Yes };

using SourceFactory =
    std::function<Result<std::unique_ptr<musicd::io::IByteReader>>()>;

// 缓存再验证的结果。ok=false 表示这次校验没完成（网络失败等），视同未变化，
// 也不刷新 validated_at。changed 由缓存库结合已存 etag 判定，回调自己算的
// 结果只作参考。
struct CacheValidation {
  bool ok = false;
  bool changed = false;
  std::string etag;
};

// 再验证回调：无参闭包，重新向上游确认一次。缓存库只在「命中且 stale」
// 时在后台线程调用它，不会阻塞请求。
using CacheValidator = std::function<CacheValidation()>;

struct Stats {
  std::uint64_t entries = 0;
  std::uintmax_t bytes = 0;
};

// 缓存库配置。路径由组合根注入，库里不硬编码 img_tmp。
struct CacheLibraryOptions {
  // false 时 init 不建目录/DB，open 直接回源（不缓存）。
  bool enabled = true;
  // 缓存文件根目录。
  std::filesystem::path directory;
  // 为空时使用 directory/cache.db。
  std::filesystem::path database_path;
  // 软上限；0 表示不限制。
  std::uintmax_t max_bytes = 0;
  // 0 表示不按 TTL 清理。
  // 再验证间隔（毫秒）：命中且超过该值才入队验证，0 表示每次命中都验证。
  std::int64_t revalidate_interval_ms = 604800000;
  // 后台再验证线程数；0 = 关闭后台再验证。
  int revalidate_workers = 2;
  // 再验证队列容量；0 = 不限制。
  std::size_t revalidate_queue_capacity = 256;
  // 0 表示不启动后台 GC 线程。
  int gc_interval_seconds = 3600;
};

// 共享的缓存库：descriptor -> key 映射、match/create、DB、GC 与容量。
//
// 线程安全：SQLite 连接按线程各自持有（见 cache_library.cpp 的 openDb），
// 不跨线程共享；小范围写操作用库内互斥量串行化。
//
// 条目状态通过 shared_ptr<CacheEntryState> 在句柄间共享，库内只保留
// weak_ptr 注册表：GC 通过 lock() 判断是否还有 live reader；只拿 path()
// 不会延长生命周期。
class CacheLibrary {
public:
  explicit CacheLibrary(CacheLibraryOptions options);
  virtual ~CacheLibrary();

  CacheLibrary(const CacheLibrary &) = delete;
  CacheLibrary &operator=(const CacheLibrary &) = delete;

  // 建目录、建 DB、建 schema；重复调用幂等。
  bool init(std::string &error);
  void shutdown();
  bool ready() const noexcept;
  bool enabled() const noexcept;

  const std::filesystem::path &database_path() const noexcept;

  // 命中返回只读对象；未命中返回 NotFound。库会顺带把 last_hit_at 推到当前。
  // validator 非空且条目已过期（超过 7 天未校验）时，条目会被排入后台校验。
  virtual Result<std::shared_ptr<const CacheObject>>
  match(const ImageCacheDescriptor &desc, CacheValidator validator = {});

  // 仅创建临时写对象，commit 才落库。已有条目且 overwrite == No 时返回
  // Conflict。返回对象的 write/commit 由步骤 2 的 CacheWriteObject 实现。
  virtual Result<std::shared_ptr<CacheObject>>
  create(const ImageCacheDescriptor &desc, Overwrite overwrite);

  // 命中 -> 直接读缓存；未命中 -> source_factory() 懒打开后返回 tee 写流。
  // 命中但条目已失效时先尝试回源覆盖，回源失败才回落旧字节。
  // source_factory 在第一次需要 source 时调用。
  virtual Result<std::unique_ptr<musicd::io::IByteReader>>
  open(const ImageCacheDescriptor &desc, SourceFactory source_factory,
       std::string mime_type, CacheValidator validator = {});

  virtual void gc();
  virtual Stats stats() const;

private:
  struct Core;
  friend class CacheWriteObject;

  Result<std::shared_ptr<CacheObject>>
  create_writer(const ImageCacheDescriptor &desc, Overwrite overwrite);

  std::shared_ptr<Core> core_;
};

// 由组合根注入缓存库的小接口。库对象实现它，MediaRuntime 在注册前
// 把共享 CacheLibrary 塞进去；库不负责缓存库生命周期。
class CacheLibraryAware {
public:
  virtual ~CacheLibraryAware() = default;
  virtual void set_cache_library(std::shared_ptr<CacheLibrary> cache) = 0;
};

} // namespace media_library

#endif // MEDIA_LIBRARY_CACHE_LIBRARY_H
