#include "core/request_cancel.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace musicd {
namespace {

constexpr std::int64_t kNoDeadline = -1;
constexpr std::int64_t kNoBudget = -1;

} // namespace

struct RequestCancel::Entry {
  enum class State { Active, Running, Done, Cancelled };

  std::mutex mutex;
  std::condition_variable cv;
  State state = State::Active;
  std::function<void()> callback;
  std::thread::id running_thread{};
};

struct RequestCancel::State {
  std::mutex mutex;
  std::vector<std::shared_ptr<Entry>> entries;
};

RequestCancel::Subscription::Subscription() = default;

RequestCancel::Subscription::Subscription(Subscription &&other) noexcept
    : state_(std::move(other.state_)), entry_(std::move(other.entry_)) {}

RequestCancel::Subscription &RequestCancel::Subscription::operator=(
    Subscription &&other) noexcept {
  if (this != &other) {
    reset();
    state_ = std::move(other.state_);
    entry_ = std::move(other.entry_);
  }
  return *this;
}

RequestCancel::Subscription::~Subscription() { reset(); }

RequestCancel::Subscription::Subscription(std::weak_ptr<State> state,
                                          std::shared_ptr<Entry> entry) noexcept
    : state_(std::move(state)), entry_(std::move(entry)) {}

RequestCancel::Subscription::operator bool() const noexcept {
  return entry_ != nullptr;
}

void RequestCancel::Subscription::reset() noexcept {
  auto entry = std::move(entry_);
  auto state = state_.lock();
  state_.reset();
  if (!entry) {
    return;
  }

  bool remove_from_registry = false;
  bool wait_for_running = false;
  {
    std::lock_guard<std::mutex> lock(entry->mutex);
    if (entry->state == Entry::State::Active) {
      entry->state = Entry::State::Cancelled;
      entry->callback = nullptr;
      remove_from_registry = true;
    } else if (entry->state == Entry::State::Running) {
      if (entry->running_thread == std::this_thread::get_id()) {
        // 回调内销毁自己的句柄：不能等待自己，只标记失活。
        entry->state = Entry::State::Cancelled;
        entry->callback = nullptr;
      } else {
        wait_for_running = true;
      }
    }
  }

  if (remove_from_registry && state) {
    std::lock_guard<std::mutex> lock(state->mutex);
    auto &entries = state->entries;
    entries.erase(std::remove(entries.begin(), entries.end(), entry),
                  entries.end());
  }

  if (wait_for_running) {
    std::unique_lock<std::mutex> lock(entry->mutex);
    entry->cv.wait(lock, [&entry] {
      return entry->state != Entry::State::Running;
    });
  }
}

RequestCancel::RequestCancel(std::optional<std::int64_t> deadline_ms)
    : reason_(StopReason::None), deadline_(deadline_ms.value_or(kNoDeadline)),
      budget_(kNoBudget), state_(std::make_shared<State>()) {
  if (deadline_ms.has_value()) {
    const std::int64_t remaining = *deadline_ms - monotonic_ms();
    budget_.store(remaining > 0 ? remaining : 0, std::memory_order_relaxed);
  }
}

RequestCancel::~RequestCancel() = default;

bool RequestCancel::cancel(StopReason why) const noexcept {
  if (why == StopReason::None) {
    return false;
  }
  StopReason expected = StopReason::None;
  if (!reason_.compare_exchange_strong(expected, why,
                                       std::memory_order_acq_rel,
                                       std::memory_order_relaxed)) {
    return false;
  }
  try {
    dispatch_cancelled();
  } catch (...) {
  }
  return true;
}

RequestCancel::Subscription
RequestCancel::on_cancel(std::function<void()> callback) const {
  if (!callback) {
    return {};
  }
  auto entry = std::make_shared<Entry>();
  entry->callback = std::move(callback);

  bool invoke_now = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (stopped()) {
      invoke_now = true;
    } else {
      state_->entries.push_back(entry);
    }
  }

  if (invoke_now) {
    auto cb = std::move(entry->callback);
    if (cb) {
      try {
        cb();
      } catch (...) {
      }
    }
    return {};
  }
  return Subscription{state_, std::move(entry)};
}

StopReason RequestCancel::reason() const noexcept {
  return reason_.load(std::memory_order_relaxed);
}

bool RequestCancel::stopped() const noexcept {
  return reason() != StopReason::None;
}

std::optional<std::int64_t> RequestCancel::deadline() const noexcept {
  const std::int64_t value = deadline_.load(std::memory_order_relaxed);
  if (value == kNoDeadline) {
    return std::nullopt;
  }
  return value;
}

bool RequestCancel::expired() const noexcept {
  const std::int64_t value = deadline_.load(std::memory_order_relaxed);
  return value != kNoDeadline && monotonic_ms() >= value;
}

bool RequestCancel::arm_deadline(std::int64_t budget_ms) noexcept {
  if (budget_ms <= 0 || stopped()) {
    return false;
  }
  const std::int64_t target = monotonic_ms() + budget_ms;
  const std::int64_t current = deadline_.load(std::memory_order_relaxed);
  if (current != kNoDeadline && target <= current) {
    return false;
  }
  budget_.store(budget_ms, std::memory_order_relaxed);
  deadline_.store(target, std::memory_order_relaxed);
  return true;
}

bool RequestCancel::refresh_deadline() noexcept {
  const std::int64_t budget = budget_.load(std::memory_order_relaxed);
  if (budget == kNoBudget) {
    return false;
  }
  return arm_deadline(budget);
}

void RequestCancel::clear_deadline() noexcept {
  deadline_.store(kNoDeadline, std::memory_order_relaxed);
  budget_.store(kNoBudget, std::memory_order_relaxed);
}

bool RequestCancel::should_stop() const noexcept {
  if (stopped()) {
    return true;
  }
  if (expired()) {
    cancel(StopReason::Deadline);
    return true;
  }
  return false;
}

void RequestCancel::dispatch_cancelled() const noexcept {
  std::vector<std::shared_ptr<Entry>> entries;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    entries.swap(state_->entries);
  }

  for (auto &entry : entries) {
    if (!entry) {
      continue;
    }
    std::function<void()> callback;
    {
      std::lock_guard<std::mutex> lock(entry->mutex);
      if (entry->state != Entry::State::Active) {
        continue;
      }
      entry->state = Entry::State::Running;
      entry->running_thread = std::this_thread::get_id();
      callback = std::move(entry->callback);
    }
    if (callback) {
      try {
        callback();
      } catch (...) {
      }
    }
    {
      std::lock_guard<std::mutex> lock(entry->mutex);
      entry->callback = nullptr;
      entry->running_thread = {};
      if (entry->state == Entry::State::Running) {
        entry->state = Entry::State::Done;
      }
    }
    entry->cv.notify_all();
  }
}

std::int64_t monotonic_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

} // namespace musicd
