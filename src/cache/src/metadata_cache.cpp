#include "cache/metadata_cache.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>

namespace media_library {
namespace {

using Clock = std::chrono::steady_clock;

enum class Kind : std::uint8_t {
  Track,
  Album,
  Artist,
  AlbumInfo,
  ArtistInfo,
  Playlist,
};

struct Key {
  Kind kind;
  std::string ns;
  std::string id;

  bool operator==(const Key &other) const noexcept {
    return kind == other.kind && ns == other.ns && id == other.id;
  }
};

struct KeyHash {
  std::size_t operator()(const Key &key) const noexcept {
    std::size_t seed = std::hash<int>{}(static_cast<int>(key.kind));
    seed ^= std::hash<std::string>{}(key.ns) + 0x9e3779b9u + (seed << 6) +
            (seed >> 2);
    seed ^= std::hash<std::string>{}(key.id) + 0x9e3779b9u + (seed << 6) +
            (seed >> 2);
    return seed;
  }
};

using Value = std::variant<std::shared_ptr<const Track>,
                           std::shared_ptr<const Album>,
                           std::shared_ptr<const Artist>,
                           std::shared_ptr<const AlbumInfo>,
                           std::shared_ptr<const ArtistInfo>,
                           std::shared_ptr<const Playlist>>;

struct Entry {
  Value value;
  Clock::time_point stored_at;
  std::uint64_t generation = 0;
  std::list<Key>::iterator lru;
};

struct State {
  State(std::shared_ptr<musicd::ITaskPool> pool_in,
        const MetadataCacheOptions &options)
      : pool(std::move(pool_in)), max_entries(options.max_entries),
        now(options.now ? options.now : default_now()) {}

  static std::function<Clock::time_point()> default_now() {
    return [] { return Clock::now(); };
  }

  std::shared_ptr<musicd::ITaskPool> pool;
  std::size_t max_entries;
  std::function<Clock::time_point()> now;

  std::mutex mutex;
  std::unordered_map<Key, Entry, KeyHash> entries;
  std::list<Key> lru;
  std::unordered_map<Key, std::uint64_t, KeyHash> pending;
  std::uint64_t generation = 0;
};

// 任务被线程池丢弃时不会执行任务体，因此清 pending 必须依赖析构，而不能只写在
// 任务末尾。
struct PendingGuard {
  PendingGuard(std::weak_ptr<State> state_in, Key key_in,
               std::uint64_t generation_in)
      : state(std::move(state_in)), key(std::move(key_in)),
        generation(generation_in) {}

  ~PendingGuard() { clear(); }

  void clear() {
    if (auto locked = state.lock()) {
      std::lock_guard<std::mutex> lock(locked->mutex);
      auto it = locked->pending.find(key);
      if (it != locked->pending.end() && it->second == generation) {
        locked->pending.erase(it);
      }
    }
  }

  std::weak_ptr<State> state;
  Key key;
  std::uint64_t generation;
};

void evict_if_needed(State &state) {
  if (state.max_entries == 0) {
    return;
  }
  while (state.entries.size() > state.max_entries && !state.lru.empty()) {
    const Key victim = state.lru.back();
    state.entries.erase(victim);
    state.lru.pop_back();
  }
}

template <typename T> Result<T> invalid_request(std::string message) {
  return Result<T>::failure(
      Error::make(ErrorCode::InvalidRequest, std::move(message)));
}

class MetadataCache final : public IMetadataCache {
public:
  MetadataCache(std::shared_ptr<musicd::ITaskPool> pool,
                const MetadataCacheOptions &options)
      : state_(std::make_shared<State>(std::move(pool), options)) {}

  Result<std::shared_ptr<const Track>>
  get_track(const MetadataCacheKey &key, const MetadataCacheConfig &config,
            std::function<Result<Track>()> fetch,
            std::function<Result<Track>(musicd::RequestCancel &)> revalidate)
      override {
    return get_impl<Track>(Kind::Track, key, config, std::move(fetch),
                           std::move(revalidate));
  }

  Result<std::shared_ptr<const Album>>
  get_album(const MetadataCacheKey &key, const MetadataCacheConfig &config,
            std::function<Result<Album>()> fetch,
            std::function<Result<Album>(musicd::RequestCancel &)> revalidate)
      override {
    return get_impl<Album>(Kind::Album, key, config, std::move(fetch),
                           std::move(revalidate));
  }

  Result<std::shared_ptr<const Artist>>
  get_artist(const MetadataCacheKey &key, const MetadataCacheConfig &config,
             std::function<Result<Artist>()> fetch,
             std::function<Result<Artist>(musicd::RequestCancel &)> revalidate)
      override {
    return get_impl<Artist>(Kind::Artist, key, config, std::move(fetch),
                            std::move(revalidate));
  }

  Result<std::shared_ptr<const AlbumInfo>>
  get_album_info(const MetadataCacheKey &key,
                 const MetadataCacheConfig &config,
                 std::function<Result<AlbumInfo>()> fetch,
                 std::function<Result<AlbumInfo>(musicd::RequestCancel &)>
                     revalidate) override {
    return get_impl<AlbumInfo>(Kind::AlbumInfo, key, config, std::move(fetch),
                               std::move(revalidate));
  }

  Result<std::shared_ptr<const ArtistInfo>>
  get_artist_info(const MetadataCacheKey &key,
                  const MetadataCacheConfig &config,
                  std::function<Result<ArtistInfo>()> fetch,
                  std::function<Result<ArtistInfo>(musicd::RequestCancel &)>
                      revalidate) override {
    return get_impl<ArtistInfo>(Kind::ArtistInfo, key, config,
                                std::move(fetch), std::move(revalidate));
  }

  Result<std::shared_ptr<const Playlist>>
  get_playlist(const MetadataCacheKey &key, const MetadataCacheConfig &config,
               std::function<Result<Playlist>()> fetch,
               std::function<Result<Playlist>(musicd::RequestCancel &)>
                   revalidate) override {
    return get_impl<Playlist>(Kind::Playlist, key, config, std::move(fetch),
                              std::move(revalidate));
  }

  void invalidate(const MetadataCacheKey &key) override {
    auto state = state_;
    std::lock_guard<std::mutex> lock(state->mutex);
    for (auto it = state->entries.begin(); it != state->entries.end();) {
      if (it->first.ns == key.ns && it->first.id == key.id) {
        state->lru.erase(it->second.lru);
        it = state->entries.erase(it);
      } else {
        ++it;
      }
    }
    // 清掉待验证任务，避免它们继续占着 pending 名额；即使任务已经拿到
    // generation，也会因为条目不存在或 generation 不匹配而放弃写回。
    for (auto it = state->pending.begin(); it != state->pending.end();) {
      if (it->first.ns == key.ns && it->first.id == key.id) {
        it = state->pending.erase(it);
      } else {
        ++it;
      }
    }
  }

private:
  template <typename T>
  Result<std::shared_ptr<const T>>
  get_impl(Kind kind, const MetadataCacheKey &key,
           const MetadataCacheConfig &config,
           std::function<Result<T>()> fetch,
           std::function<Result<T>(musicd::RequestCancel &)> revalidate) {
    using Snapshot = std::shared_ptr<const T>;
    using CacheResult = Result<Snapshot>;

    if (!fetch) {
      return invalid_request<Snapshot>("fetch callback is required");
    }
    if (config.enabled && !revalidate) {
      return invalid_request<Snapshot>(
          "revalidate callback is required when cache is enabled");
    }

    if (!config.enabled) {
      auto fetched = fetch();
      if (!fetched.ok()) {
        return CacheResult::failure(std::move(fetched.error()));
      }
      return CacheResult::success(
          std::make_shared<T>(std::move(fetched).value()));
    }

    const Key internal_key{kind, key.ns, key.id};
    auto state = state_;

    Snapshot snapshot;
    bool needs_validation = false;
    std::uint64_t generation = 0;

    {
      std::lock_guard<std::mutex> lock(state->mutex);
      auto entry = state->entries.find(internal_key);
      if (entry != state->entries.end()) {
        auto *stored = std::get_if<Snapshot>(&entry->second.value);
        if (stored != nullptr && *stored) {
          snapshot = *stored;
          state->lru.splice(state->lru.begin(), state->lru,
                            entry->second.lru);
          const auto age = state->now() - entry->second.stored_at;
          const bool stale = config.ttl <= std::chrono::milliseconds::zero() ||
                             age >= config.ttl;
          if (stale &&
              state->pending.find(internal_key) == state->pending.end()) {
            state->pending.emplace(internal_key, entry->second.generation);
            needs_validation = true;
            generation = entry->second.generation;
          }
        }
      }
    }

    if (snapshot) {
      if (needs_validation) {
        auto guard = std::make_shared<PendingGuard>(
            std::weak_ptr<State>(state), internal_key, generation);
        auto task = [weak_state = std::weak_ptr<State>(state),
                     internal_key = internal_key, generation = generation,
                     revalidate = std::move(revalidate), guard](
                        musicd::RequestCancel &cancel) {
          (void)guard;
          auto locked = weak_state.lock();
          if (!locked) {
            return;
          }
          if (cancel.should_stop()) {
            return;
          }

          auto revalidated = revalidate(cancel);
          if (!revalidated.ok()) {
            return;
          }
          if (cancel.should_stop()) {
            return;
          }

          auto value = std::make_shared<T>(std::move(revalidated).value());
          std::lock_guard<std::mutex> lock(locked->mutex);
          auto entry = locked->entries.find(internal_key);
          if (entry == locked->entries.end() ||
              entry->second.generation != generation) {
            return;
          }
          entry->second.value = std::move(value);
          entry->second.stored_at = locked->now();
          entry->second.generation = ++locked->generation;
          // 后台替换不是调用方命中，不移动 LRU 位置。
        };

        const auto outcome = state->pool->submit(std::move(task));
        if (outcome != musicd::SubmitOutcome::Accepted) {
          guard->clear();
        }
      }
      return CacheResult::success(std::move(snapshot));
    }

    auto fetched = fetch();
    if (!fetched.ok()) {
      return CacheResult::failure(std::move(fetched.error()));
    }
    auto value = std::make_shared<T>(std::move(fetched).value());
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      auto entry = state->entries.find(internal_key);
      if (entry == state->entries.end()) {
        state->lru.push_front(internal_key);
        Entry inserted;
        inserted.value = value;
        inserted.stored_at = state->now();
        inserted.generation = ++state->generation;
        inserted.lru = state->lru.begin();
        state->entries.emplace(internal_key, std::move(inserted));
      } else {
        entry->second.value = value;
        entry->second.stored_at = state->now();
        entry->second.generation = ++state->generation;
        state->lru.splice(state->lru.begin(), state->lru,
                          entry->second.lru);
      }
      evict_if_needed(*state);
    }
    return CacheResult::success(std::move(value));
  }

  std::shared_ptr<State> state_;
};

} // namespace

std::shared_ptr<IMetadataCache>
make_metadata_cache(std::shared_ptr<musicd::ITaskPool> validator_pool,
                    const MetadataCacheOptions &options) {
  if (!validator_pool) {
    return nullptr;
  }
  return std::make_shared<MetadataCache>(std::move(validator_pool), options);
}

} // namespace media_library
