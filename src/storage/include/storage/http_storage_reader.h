#ifndef STORAGE_HTTP_STORAGE_READER_H
#define STORAGE_HTTP_STORAGE_READER_H

#include "core/request_cancel.h"
#include "storage/storage_reader.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace storage {

// 后端存储桥的连接参数。
struct Options {
  std::string scheme{"http"};
  std::string host{"127.0.0.1"};
  int port{5666};
  int timeout_ms{5000};
};

// 通过存储节点的 /api/entities/<uuid>/content 取字节。
class HttpStorageReader final : public IStorageReader {
public:
  // 测试缝：替换真实的 HTTP 流构造，断言 locator、超时和放弃判据。
  using StreamOpener = std::function<musicd::Result<
      std::unique_ptr<musicd::io::IByteReader>>(
      std::string locator, std::int64_t open_timeout_ms,
      musicd::CancelHook abandon)>;

  explicit HttpStorageReader(Options options);
  HttpStorageReader(Options options, StreamOpener opener);

  musicd::Result<std::unique_ptr<musicd::io::IByteReader>>
  open(std::string_view entity_id, const OpenOptions &options) const override;

private:
  std::string url_for(std::string_view entity_id) const;
  std::int64_t timeout_for(const OpenOptions &options) const;

  Options options_;
  StreamOpener opener_;
};

} // namespace storage

#endif // STORAGE_HTTP_STORAGE_READER_H
