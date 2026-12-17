#ifndef MEDIA_LIBRARY_LIBRARY_PRIORITY_H
#define MEDIA_LIBRARY_LIBRARY_PRIORITY_H

#include <cstdint>
#include <map>
#include <optional>
#include <shared_mutex>
#include <string>

namespace media_library {

// 运行期数字优先级表：aspect -> library_id -> int32。
//
// 只保存数字，不缓存最终顺序。配置层与插件层分开保存，合并时插件层不会
// 覆盖配置层；两层库 ID 不重叠（插件不能注册配置里已有的 ID），因此合并
// 结果唯一。所有读写共用一把共享互斥锁。
class LibraryPriorityTable {
public:
  using AspectMap = std::map<std::string, std::int32_t>;
  using Snapshot = std::map<std::string, AspectMap>;

  LibraryPriorityTable() = default;
  LibraryPriorityTable(const LibraryPriorityTable &) = delete;
  LibraryPriorityTable &operator=(const LibraryPriorityTable &) = delete;

  // 整份替换配置层；只影响配置库。
  void replace_config(const Snapshot &next);

  // 插件层单条写入/删除。
  void set_plugin(const std::string &aspect, const std::string &library_id,
                  std::int32_t value);
  void remove_plugin(const std::string &library_id);

  // 某个 aspect 的合并视图；未配置返回空映射。
  AspectMap numbers(const std::string &aspect) const;

  // 单库数字；没有数字返回 nullopt（不表示 0）。
  std::optional<std::int32_t> value(const std::string &aspect,
                                    const std::string &library_id) const;

private:
  mutable std::shared_mutex mutex_;
  Snapshot config_;
  Snapshot plugin_;
};

} // namespace media_library

#endif // MEDIA_LIBRARY_LIBRARY_PRIORITY_H
