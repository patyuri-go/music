#ifndef CORE_CONFIG_FILE_H
#define CORE_CONFIG_FILE_H

#include "core/config_store.h"

#include <chrono>
#include <filesystem>
#include <memory>

namespace config {

// 把配置快照异步写回原始 config.json。
//
// 写入策略：
//   - save() 只登记最新快照；500ms 内的多次 save 合并成一次写盘；
//   - 正常析构时丢弃尚未写盘的快照，不强制 flush；
//   - 解析原文件后覆盖已知字段，保留未知字段；libraries 数组整体替换；
//   - 临时文件与目标文件同目录，fsync 后 rename；
//   - 原文件不存在或解析失败时只记日志并跳过，不创建新文件。
class FileConfigPersister final : public IConfigPersister {
public:
  explicit FileConfigPersister(
      std::filesystem::path path,
      std::chrono::milliseconds debounce = std::chrono::milliseconds(500));
  ~FileConfigPersister() override;

  FileConfigPersister(const FileConfigPersister &) = delete;
  FileConfigPersister &operator=(const FileConfigPersister &) = delete;

  musicd::Status save(std::shared_ptr<const Config> config) override;

private:
  class Impl;
  std::shared_ptr<Impl> impl_;
};

} // namespace config

#endif // CORE_CONFIG_FILE_H
