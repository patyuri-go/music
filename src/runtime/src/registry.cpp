#include "media/registry.h"

#include <chrono>

#include <algorithm>
#include <condition_variable>
#include <map>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <unordered_map>

namespace media_library {

std::string_view platform_kind_name(PlatformKind kind) noexcept {
  switch (kind) {
  case PlatformKind::Local:
    return "local";
  case PlatformKind::WebDav:
    return "webdav";
  case PlatformKind::NetEase:
    return "netease";
  case PlatformKind::Lua:
    return "lua";
  case PlatformKind::Other:
    return "other";
  }
  return "other";
}

PlatformKind platform_kind_from(std::string_view text) noexcept {
  if (text == "local") {
    return PlatformKind::Local;
  }
  if (text == "webdav") {
    return PlatformKind::WebDav;
  }
  if (text == "netease" || text == "cloudmusic") {
    return PlatformKind::NetEase;
  }
  if (text == "lua") {
    return PlatformKind::Lua;
  }
  return PlatformKind::Other;
}

std::string_view health_state_name(HealthState state) noexcept {
  switch (state) {
  case HealthState::Ok:
    return "ok";
  case HealthState::Degraded:
    return "degraded";
  case HealthState::Unauthenticated:
    return "unauthenticated";
  case HealthState::RateLimited:
    return "rate_limited";
  case HealthState::Unavailable:
    return "unavailable";
  }
  return "unavailable";
}

namespace {

// 健康状态排序权重：数字越小越优先（5.2.5 排序信号第 3 项）。
int health_rank(HealthState state) noexcept {
  switch (state) {
  case HealthState::Ok:
    return 0;
  case HealthState::Degraded:
    return 1;
  case HealthState::RateLimited:
    return 2;
  case HealthState::Unauthenticated:
    return 3;
  case HealthState::Unavailable:
    return 4;
  }
  return 4;
}

bool is_open_circuit_failure(ErrorCode code) noexcept {
  switch (code) {
  case ErrorCode::ProviderUnavailable:
  case ErrorCode::Timeout:
  case ErrorCode::Internal:
    return true;
  case ErrorCode::InvalidRequest:
  case ErrorCode::NotFound:
  case ErrorCode::AuthRequired:
  case ErrorCode::PermissionDenied:
  case ErrorCode::Unsupported:
  case ErrorCode::RateLimited:
  case ErrorCode::PlaybackExpired:
  case ErrorCode::Conflict:
  case ErrorCode::Cancelled:
    return false;
  }
  return false;
}

// 与 CallContext::deadline_ms 同一时基（steady_clock 毫秒）。
// 注意：不能与库返回的 now_ms（调用方传入）混用——后者只用于熔断/限流窗口。
std::int64_t lease_now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

struct Entry {
  std::shared_ptr<Library> library;
  LibraryRegistration registration;
  CapabilitySet capabilities;
  HealthSnapshot health;

  // 运行时状态。
  int in_flight = 0;
  int consecutive_failures = 0;
  std::int64_t circuit_open_until_ms = 0;
  std::int64_t rate_limited_until_ms = 0;
  bool stopping = false;
  int registration_order = 0;
};

class LibraryRegistryImpl final
    : public LibraryRegistry,
      public std::enable_shared_from_this<LibraryRegistryImpl> {
public:
  Status add(std::shared_ptr<Library> library,
             const LibraryRegistration &registration) override {
    if (!library) {
      return Status::failure(
          Error::make(ErrorCode::InvalidRequest, "library must not be null"));
    }
    if (registration.library_id.empty()) {
      return Status::failure(
          Error::make(ErrorCode::InvalidRequest, "library_id must not be empty"));
    }

    const LibraryIdentity identity = library->identity();
    if (identity.library_id != registration.library_id) {
      return Status::failure(Error::make(
          ErrorCode::InvalidRequest,
          "registration.library_id does not match library identity"));
    }

    CapabilitySet capabilities = library->capabilities();

    std::unique_lock lock(mutex_);
    if (stopping_) {
      return Status::failure(Error::make(
          ErrorCode::ProviderUnavailable, "registry is shutting down"));
    }
    if (entries_.count(registration.library_id) != 0) {
      return Status::failure(Error::make(
          ErrorCode::Conflict,
          "library already registered: " + registration.library_id));
    }

    Entry entry;
    entry.library = std::move(library);
    entry.registration = registration;
    entry.capabilities = std::move(capabilities);
    entry.health.state = registration.initial_health;
    entry.health.reason = registration.initial_health_reason;
    entry.health.checked_at = 0;
    entry.registration_order = next_order_++;

    entries_.emplace(registration.library_id, std::move(entry));
    rebuild_index_locked();
    return Status::success();
  }

  Status remove(std::string_view library_id) override {
    std::shared_ptr<Library> closed;
    {
      std::unique_lock lock(mutex_);
      const auto it = entries_.find(std::string(library_id));
      if (it == entries_.end()) {
        return Status::failure(Error::make(
            ErrorCode::NotFound,
            "library not registered: " + std::string(library_id)));
      }
      it->second.stopping = true;
      closed = it->second.library;
      entries_.erase(it);
      rebuild_index_locked();
      // 排队等名额的调用方需要醒来发现自己已无处可等。
      cv_.notify_all();
    }
    // close() 在锁外调用：它可能阻塞，不能让注册表跟着卡住。
    if (closed) {
      closed->close();
    }
    return Status::success();
  }

  std::optional<LibraryRegistration>
  find(std::string_view library_id) const override {
    std::shared_lock lock(mutex_);
    const auto it = entries_.find(std::string(library_id));
    if (it == entries_.end()) {
      return std::nullopt;
    }
    return it->second.registration;
  }

  std::shared_ptr<Library>
  library(std::string_view library_id) const override {
    std::shared_lock lock(mutex_);
    const auto it = entries_.find(std::string(library_id));
    if (it == entries_.end()) {
      return nullptr;
    }
    return it->second.library;
  }

  std::optional<CapabilitySet>
  capabilities(std::string_view library_id) const override {
    std::shared_lock lock(mutex_);
    const auto it = entries_.find(std::string(library_id));
    if (it == entries_.end()) {
      return std::nullopt;
    }
    return it->second.capabilities;
  }

  std::vector<LibraryRegistration> list() const override {
    std::shared_lock lock(mutex_);
    std::vector<LibraryRegistration> result;
    result.reserve(entries_.size());
    for (const auto &pair : entries_) {
      result.push_back(pair.second.registration);
    }
    std::sort(result.begin(), result.end(),
              [](const LibraryRegistration &a, const LibraryRegistration &b) {
                return a.library_id < b.library_id;
              });
    return result;
  }

  std::vector<std::string> fallback_order() const override {
    std::shared_lock lock(mutex_);
    std::vector<const Entry *> picked;
    picked.reserve(entries_.size());
    for (const auto &pair : entries_) {
      picked.push_back(&pair.second);
    }
    std::sort(picked.begin(), picked.end(), [](const Entry *a, const Entry *b) {
      const int rank_a = health_rank(a->health.state);
      const int rank_b = health_rank(b->health.state);
      if (rank_a != rank_b) {
        return rank_a < rank_b;
      }
      const bool local_a = a->registration.platform == PlatformKind::Local;
      const bool local_b = b->registration.platform == PlatformKind::Local;
      if (local_a != local_b) {
        return local_a;
      }
      if (a->registration_order != b->registration_order) {
        return a->registration_order < b->registration_order;
      }
      return a->registration.library_id < b->registration.library_id;
    });

    std::vector<std::string> result;
    result.reserve(picked.size());
    for (const Entry *entry : picked) {
      result.push_back(entry->registration.library_id);
    }
    return result;
  }

  std::vector<LibraryRegistration>
  candidates(CapabilityId capability, bool require_available) const override {
    std::shared_lock lock(mutex_);

    // 5.2.4：索引只按 supported 建立，available 在查询时过滤。
    const auto index_it = capability_index_.find(capability);
    if (index_it == capability_index_.end()) {
      return {};
    }

    std::vector<std::string> picked;
    picked.reserve(index_it->second.size());
    for (const std::string &library_id : index_it->second) {
      const auto entry_it = entries_.find(library_id);
      if (entry_it == entries_.end()) {
        continue;
      }
      const Entry &entry = entry_it->second;
      if (!entry.registration.enabled || entry.stopping) {
        continue;
      }
      if (!entry.capabilities.supports(capability)) {
        continue;
      }
      if (require_available && !entry.capabilities.available(capability)) {
        continue;
      }
      // 熔断打开的实例不进候选（5.2.5 硬过滤第 5 条）。
      if (entry.circuit_open_until_ms > last_now_ms_) {
        continue;
      }
      // 只保存 library_id，排序与读取时再回到 entries_ 取，
      // 避免持有指向容器元素的裸指针（5.2.5 要求的排序信号仍在）。
      picked.push_back(entry.registration.library_id);
    }

    // 5.2.5 排序信号：健康状态 > 本地优先 > 稳定决胜项。
    const auto &entries = entries_;
    std::sort(picked.begin(), picked.end(),
              [&entries](const std::string &id_a, const std::string &id_b) {
                const Entry &a = entries.at(id_a);
                const Entry &b = entries.at(id_b);
                const int rank_a = health_rank(a.health.state);
                const int rank_b = health_rank(b.health.state);
                if (rank_a != rank_b) {
                  return rank_a < rank_b;
                }
                const bool local_a =
                    a.registration.platform == PlatformKind::Local;
                const bool local_b =
                    b.registration.platform == PlatformKind::Local;
                if (local_a != local_b) {
                  return local_a;
                }
                // 稳定决胜项：注册顺序，其次 library_id。
                if (a.registration_order != b.registration_order) {
                  return a.registration_order < b.registration_order;
                }
                return a.registration.library_id < b.registration.library_id;
              });

    std::vector<LibraryRegistration> result;
    result.reserve(picked.size());
    for (const std::string &id : picked) {
      result.push_back(entries.at(id).registration);
    }
    return result;
  }

  HealthSnapshot health(std::string_view library_id) const override {
    std::shared_lock lock(mutex_);
    const auto it = entries_.find(std::string(library_id));
    if (it == entries_.end()) {
      HealthSnapshot snapshot;
      snapshot.state = HealthState::Unavailable;
      snapshot.reason = ErrorCode::NotFound;
      return snapshot;
    }
    return it->second.health;
  }

  Status refresh_capabilities(std::string_view library_id) override {
    std::shared_ptr<Library> library;
    {
      std::shared_lock lock(mutex_);
      const auto it = entries_.find(std::string(library_id));
      if (it == entries_.end()) {
        return Status::failure(Error::make(
            ErrorCode::NotFound,
            "library not registered: " + std::string(library_id)));
      }
      library = it->second.library;
    }

    // 在锁外读能力：capabilities() 可能访问账号状态。
    CapabilitySet refreshed = library->capabilities();

    std::unique_lock lock(mutex_);
    const auto it = entries_.find(std::string(library_id));
    if (it == entries_.end()) {
      return Status::failure(Error::make(
          ErrorCode::NotFound, "library removed during refresh"));
    }
    it->second.capabilities = std::move(refreshed);
    rebuild_index_locked();
    return Status::success();
  }

  Result<LibraryLease> acquire(std::string_view library_id,
                               CapabilityId capability,
                               std::int64_t now_ms,
                               const CallContext &ctx) override {
    if (library_id.empty()) {
      return Result<LibraryLease>::failure(
          Error::make(ErrorCode::InvalidRequest, "library id is required"));
    }
    const std::string id(library_id);

    if (!find(id).has_value()) {
      Error error = Error::make(ErrorCode::InvalidRequest,
                                "unknown library: " + id);
      error.library_id = id;
      return Result<LibraryLease>::failure(std::move(error));
    }

    std::shared_ptr<Library> instance = library(id);
    if (instance == nullptr) {
      Error error = Error::make(ErrorCode::ProviderUnavailable,
                                "library is not available: " + id);
      error.library_id = id;
      return Result<LibraryLease>::failure(std::move(error));
    }

    const auto capabilities_of = capabilities(id);
    if (!capabilities_of.has_value() ||
        !capabilities_of->supports(capability)) {
      Error error = Error::make(
          ErrorCode::Unsupported,
          "library does not support the requested capability");
      error.library_id = id;
      error.capability = std::string(capability_name(capability));
      return Result<LibraryLease>::failure(std::move(error));
    }

    // 5.2.6：并发上限、熔断、限流在这里统一拦截。
    // 并发上限会排队等待名额，因此这一行可能阻塞；ctx 停止就放弃。
    const Status admitted = admit(id, now_ms, ctx);
    if (!admitted.ok()) {
      return Result<LibraryLease>::failure(admitted.error());
    }
    return Result<LibraryLease>::success(
        LibraryLease(shared_from_this(), id, std::move(instance)));
  }

  Status admit(std::string_view library_id, std::int64_t now_ms,
               const CallContext &ctx) override {
    std::unique_lock lock(mutex_);
    note_now_locked(now_ms);

    const auto it = entries_.find(std::string(library_id));
    if (it == entries_.end()) {
      return Status::failure(Error::make(
          ErrorCode::NotFound,
          "library not registered: " + std::string(library_id)));
    }
    Entry &entry = it->second;

    if (stopping_ || entry.stopping) {
      return Status::failure(Error::make(
          ErrorCode::ProviderUnavailable, "library is shutting down"));
    }
    if (!entry.registration.enabled) {
      return Status::failure(
          Error::make(ErrorCode::ProviderUnavailable, "library is disabled"));
    }
    if (entry.circuit_open_until_ms > now_ms) {
      Error error = Error::make(ErrorCode::ProviderUnavailable,
                                "circuit is open for this library");
      error.retryable = true;
      error.retry_after = entry.circuit_open_until_ms - now_ms;
      error.library_id = entry.registration.library_id;
      return Status::failure(std::move(error));
    }
    if (entry.rate_limited_until_ms > now_ms) {
      Error error = Error::make(ErrorCode::RateLimited,
                                "library is rate limited");
      error.retryable = true;
      error.retry_after = entry.rate_limited_until_ms - now_ms;
      error.library_id = entry.registration.library_id;
      return Status::failure(std::move(error));
    }

    // 并发名额用满时排队等待（5.2.6 修订：限流不再立即失败）。
    // 条件变量配 shared_mutex 用 _any 版本；等待期间锁是释放的。
    // 只等「名额」：release() / remove() / shutdown() 都会 notify_all。
    // 每轮都重新查表，避免等待期间条目被移除导致悬空引用。
    const std::string id(library_id);
    const std::optional<std::int64_t> deadline_ms = ctx.deadline_ms();
    while (true) {
      const auto current = entries_.find(id);
      if (current == entries_.end()) {
        return Status::failure(
            Error::make(ErrorCode::NotFound, "library not registered: " + id));
      }
      const Entry &now_entry = current->second;
      if (now_entry.in_flight <
          now_entry.registration.limits.max_concurrency) {
        break;
      }
      if (ctx.stopped()) {
        return Status::failure(ctx.stop_error());
      }
      const auto wake = [this, &id]() { return slot_or_gone_locked(id); };
      // 取消令牌没有回调，只能周期醒来检查；50ms 对释放 worker 足够，
      // 也避免把整个请求拖到 30s 的请求预算上限。
      auto slice = std::chrono::milliseconds(50);
      if (deadline_ms.has_value()) {
        const std::int64_t left = *deadline_ms - lease_now_ms();
        if (left <= 0) {
          Error error =
              Error::make(ErrorCode::Timeout, "waiting for concurrency slot");
          error.retryable = true;
          error.library_id = id;
          return Status::failure(std::move(error));
        }
        if (left < slice.count()) {
          slice = std::chrono::milliseconds(left);
        }
      }
      cv_.wait_for(lock, slice, wake);
      // 醒来后重跑全部「等也没用」的检查，并刷新 now_ms（可能等很久）。
      now_ms = lease_now_ms();
      note_now_locked(now_ms);
      const auto again = entries_.find(id);
      if (again == entries_.end()) {
        return Status::failure(
            Error::make(ErrorCode::NotFound, "library not registered: " + id));
      }
      const Entry &rechecked = again->second;
      if (stopping_ || rechecked.stopping) {
        return Status::failure(Error::make(
            ErrorCode::ProviderUnavailable, "library is shutting down"));
      }
      if (!rechecked.registration.enabled) {
        return Status::failure(
            Error::make(ErrorCode::ProviderUnavailable, "library is disabled"));
      }
      if (rechecked.circuit_open_until_ms > now_ms) {
        Error error = Error::make(ErrorCode::ProviderUnavailable,
                                  "circuit is open for this library");
        error.retryable = true;
        error.retry_after = rechecked.circuit_open_until_ms - now_ms;
        error.library_id = rechecked.registration.library_id;
        return Status::failure(std::move(error));
      }
      if (rechecked.rate_limited_until_ms > now_ms) {
        Error error =
            Error::make(ErrorCode::RateLimited, "library is rate limited");
        error.retryable = true;
        error.retry_after = rechecked.rate_limited_until_ms - now_ms;
        error.library_id = rechecked.registration.library_id;
        return Status::failure(std::move(error));
      }
    }

    {
      const auto final_it = entries_.find(id);
      if (final_it == entries_.end()) {
        return Status::failure(
            Error::make(ErrorCode::NotFound, "library not registered: " + id));
      }
      ++final_it->second.in_flight;
    }
    return Status::success();
  }

  // 等待谓词：该库已有空名额，或已经等不下去了（关停/禁用/被移除）。
  // 必须持锁调用；只读状态。
  bool slot_or_gone_locked(const std::string &id) const {
    if (stopping_) {
      return true;
    }
    const auto it = entries_.find(id);
    if (it == entries_.end()) {
      return true;
    }
    const Entry &entry = it->second;
    if (entry.stopping || !entry.registration.enabled) {
      return true;
    }
    return entry.in_flight < entry.registration.limits.max_concurrency;
  }

  void release(std::string_view library_id, const std::optional<Error> &error,
               std::int64_t now_ms) override {
    std::unique_lock lock(mutex_);
    note_now_locked(now_ms);

    const auto it = entries_.find(std::string(library_id));
    if (it == entries_.end()) {
      return;
    }
    Entry &entry = it->second;
    if (entry.in_flight > 0) {
      --entry.in_flight;
      // 名额刚空出来：唤醒在 admit 里排队等它的调用方。
      cv_.notify_all();
    }

    if (!error.has_value()) {
      entry.consecutive_failures = 0;
      entry.circuit_open_until_ms = 0;
      if (entry.health.state != HealthState::Unauthenticated) {
        entry.health.state = HealthState::Ok;
        entry.health.reason.reset();
      }
      entry.health.checked_at = now_ms;
      return;
    }

    entry.health.checked_at = now_ms;

    switch (error->code) {
    case ErrorCode::AuthRequired:
      entry.health.state = HealthState::Unauthenticated;
      entry.health.reason = ErrorCode::AuthRequired;
      return;
    case ErrorCode::RateLimited:
      entry.health.state = HealthState::RateLimited;
      entry.health.reason = ErrorCode::RateLimited;
      if (error->retry_after.has_value()) {
        entry.rate_limited_until_ms = now_ms + *error->retry_after;
      }
      return;
    case ErrorCode::Unsupported:
    case ErrorCode::PermissionDenied:
    case ErrorCode::NotFound:
    case ErrorCode::InvalidRequest:
      // 不是实例故障，不改健康状态也不累计失败。
      return;
    case ErrorCode::Cancelled:
      return;
    default:
      break;
    }

    if (!is_open_circuit_failure(error->code)) {
      return;
    }

    ++entry.consecutive_failures;
    if (entry.consecutive_failures >=
        entry.registration.limits.circuit_failure_threshold) {
      entry.circuit_open_until_ms =
          now_ms + entry.registration.limits.circuit_open_ms;
      entry.health.state = HealthState::Unavailable;
      entry.health.reason = error->code;
    } else if (entry.health.state == HealthState::Ok) {
      entry.health.state = HealthState::Degraded;
      entry.health.reason = error->code;
    }
  }

  void shutdown() noexcept override {
    std::vector<std::shared_ptr<Library>> libraries;
    {
      std::unique_lock lock(mutex_);
      if (stopping_) {
        return;
      }
      stopping_ = true;
      // 逆序关闭（5.2.7）。
      libraries.reserve(entries_.size());
      std::vector<std::pair<int, std::shared_ptr<Library>>> ordered;
      ordered.reserve(entries_.size());
      for (auto &pair : entries_) {
        pair.second.stopping = true;
        ordered.emplace_back(pair.second.registration_order,
                             pair.second.library);
      }
      std::sort(ordered.begin(), ordered.end(),
                [](const auto &a, const auto &b) { return a.first > b.first; });
      for (auto &item : ordered) {
        libraries.push_back(std::move(item.second));
      }
      entries_.clear();
      capability_index_.clear();
      // 同上：让所有排队者醒来看到 stopping_。
      cv_.notify_all();
    }

    for (auto &library : libraries) {
      if (library) {
        library->close();
      }
    }
  }

private:
  void note_now_locked(std::int64_t now_ms) {
    if (now_ms > last_now_ms_) {
      last_now_ms_ = now_ms;
    }
  }

  // 5.2.4：能力倒排索引只按 supported 建立。
  void rebuild_index_locked() {
    capability_index_.clear();
    for (const auto &pair : entries_) {
      const Entry &entry = pair.second;
      for (const CapabilityState &state : entry.capabilities.items) {
        if (state.supported) {
          capability_index_[state.id].push_back(entry.registration.library_id);
        }
      }
    }
  }

  mutable std::shared_mutex mutex_;
  // 与 shared_mutex 搭配必须用 condition_variable_any。
  // 只有 admit 在等并发名额；release / remove / shutdown 唤醒。
  std::condition_variable_any cv_;
  std::unordered_map<std::string, Entry> entries_;
  std::map<CapabilityId, std::vector<std::string>> capability_index_;
  bool stopping_ = false;
  int next_order_ = 0;
  std::int64_t last_now_ms_ = 0;
};

} // namespace

// ---------------------------------------------------------------------------
// LibraryLease：admit / release 配对的唯一入口。
// ---------------------------------------------------------------------------

LibraryLease::LibraryLease(std::shared_ptr<LibraryRegistry> registry,
                           std::string library_id,
                           std::shared_ptr<Library> library)
    : registry_(std::move(registry)),
      library_id_(std::move(library_id)),
      library_(std::move(library)) {}

LibraryLease::~LibraryLease() {
  // 兜底：只归还名额，不碰健康状态。用 Cancelled 而不是 nullopt——
  // release 收到 nullopt 会把 consecutive_failures 清零并清掉已开的熔断。
  release_with(
      Error::make(ErrorCode::Cancelled, "lease released without a result"));
}

LibraryLease::LibraryLease(LibraryLease &&other) noexcept
    : registry_(std::move(other.registry_)),
      library_id_(std::move(other.library_id_)),
      library_(std::move(other.library_)) {
  other.registry_.reset();
}

LibraryLease &LibraryLease::operator=(LibraryLease &&other) noexcept {
  if (this != &other) {
    release_with(
        Error::make(ErrorCode::Cancelled, "lease overwritten before result"));
    registry_ = std::move(other.registry_);
    library_id_ = std::move(other.library_id_);
    library_ = std::move(other.library_);
    other.registry_.reset();
  }
  return *this;
}

void LibraryLease::finish(const std::optional<Error> &error) {
  release_with(error);
}

void LibraryLease::release_with(const std::optional<Error> &error) {
  if (registry_ == nullptr) {
    return;
  }
  // 先交出所有权再调用：release 可能重入，且保证 finish 幂等。
  const std::shared_ptr<LibraryRegistry> registry = std::move(registry_);
  registry_.reset();
  registry->release(library_id_, error, lease_now_ms());
  library_id_.clear();
}

std::shared_ptr<LibraryRegistry> make_library_registry() {
  return std::make_shared<LibraryRegistryImpl>();
}

} // namespace media_library
