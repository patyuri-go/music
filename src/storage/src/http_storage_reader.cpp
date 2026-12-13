#include "storage/http_storage_reader.h"

#include "core/error.h"
#include "net/http_stream.h"

#include <algorithm>
#include <cctype>
#include <optional>
#include <utility>

namespace storage {
namespace {

std::string trim(std::string_view text) {
  std::size_t first = 0;
  while (first < text.size() &&
         std::isspace(static_cast<unsigned char>(text[first]))) {
    ++first;
  }
  std::size_t last = text.size();
  while (last > first &&
         std::isspace(static_cast<unsigned char>(text[last - 1]))) {
    --last;
  }
  return std::string(text.substr(first, last - first));
}

musicd::Result<std::unique_ptr<musicd::io::IByteReader>>
default_stream_opener(std::string locator, std::int64_t open_timeout_ms,
                      musicd::CancelHook abandon) {
  return musicd::io::make_http_stream(std::move(locator), std::string{},
                                      std::nullopt, true, open_timeout_ms, 5, 0,
                                      std::move(abandon));
}

} // namespace

bool valid_entity_id(std::string_view entity_id) {
  const std::string id = trim(entity_id);
  if (id.size() != 36) {
    return false;
  }
  for (std::size_t i = 0; i < id.size(); ++i) {
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (id[i] != '-') {
        return false;
      }
    } else if (!std::isxdigit(static_cast<unsigned char>(id[i]))) {
      return false;
    }
  }
  return true;
}

HttpStorageReader::HttpStorageReader(Options options)
    : HttpStorageReader(std::move(options), StreamOpener{}) {}

HttpStorageReader::HttpStorageReader(Options options, StreamOpener opener)
    : options_(std::move(options)), opener_(std::move(opener)) {}

std::string HttpStorageReader::url_for(std::string_view entity_id) const {
  return options_.scheme + "://" + options_.host + ":" +
         std::to_string(options_.port) + "/api/entities/" +
         std::string(entity_id) + "/content";
}

std::int64_t
HttpStorageReader::timeout_for(const OpenOptions &options) const {
  const std::int64_t configured =
      options_.timeout_ms > 0 ? options_.timeout_ms : 1;
  if (options.cancel == nullptr) {
    return configured;
  }
  const std::optional<std::int64_t> deadline = options.cancel->deadline();
  if (!deadline.has_value()) {
    return configured;
  }
  const std::int64_t left = *deadline - musicd::monotonic_ms();
  if (left <= 0) {
    return 1;
  }
  return std::min(left, configured);
}

musicd::Result<std::unique_ptr<musicd::io::IByteReader>>
HttpStorageReader::open(std::string_view entity_id,
                        const OpenOptions &options) const {
  const std::string id = trim(entity_id);
  if (!valid_entity_id(id)) {
    return musicd::Result<std::unique_ptr<musicd::io::IByteReader>>::failure(
        musicd::Error::make(musicd::ErrorCode::InvalidRequest,
                            "invalid entity id"));
  }

  musicd::CancelHook abandon;
  if (options.cancel != nullptr) {
    std::shared_ptr<musicd::RequestCancel> cancel = options.cancel;
    abandon = [cancel]() { return cancel->should_stop(); };
  }

  if (opener_) {
    return opener_(url_for(id), timeout_for(options), std::move(abandon));
  }
  return default_stream_opener(url_for(id), timeout_for(options),
                               std::move(abandon));
}

} // namespace storage
