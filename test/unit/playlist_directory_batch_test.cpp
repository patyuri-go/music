// PlaylistDirectory 批量曲目路径测试。
//
// 覆盖全局歌单写路径的原子性与 load_global 的逐项回退：
//   * update_playlist(add_tracks) 走 MediaRouter 批量解析，任一项失败则整单
//     失败、不落盘；
//   * 批量全部成功时整单写入并回执；
//   * get_playlist(全局) 走 load_global 批量补全，成功项用实时 Track、失败项
//     回退持久化快照。
// 全部使用内存 fake，不读配置、不连数据库、不访问网络。

#include "core/error.h"
#include "media/domain.h"
#include "media/library.h"
#include "media/registry.h"
#include "playlist/playlist.h"
#include "routing/media_router.h"
#include "routing/playlist_directory.h"
#include "routing/router.h"

#include <gtest/gtest.h>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using media_library::Album;
using media_library::Artist;
using media_library::Aspect;
using media_library::AspectPriority;
using media_library::CallContext;
using media_library::CapabilityId;
using media_library::CapabilitySet;
using media_library::CapabilityState;
using media_library::CatalogReader;
using media_library::EntityLinkResolver;
using media_library::EntityLinkSummary;
using media_library::EntityLinkView;
using media_library::EntityType;
using media_library::Error;
using media_library::ErrorCode;
using media_library::IPlaylistDirectory;
using media_library::Library;
using media_library::LibraryIdentity;
using media_library::LibraryRegistration;
using media_library::LibraryRegistry;
using media_library::LinkOverrides;
using media_library::LinkedRef;
using media_library::make_library_registry;
using media_library::make_media_router;
using media_library::make_memory_aggregate_priority;
using media_library::make_playlist_directory;
using media_library::make_router;
using media_library::Page;
using media_library::PageRequest;
using media_library::PlaylistEdit;
using media_library::PlaylistRef;
using media_library::Result;
using media_library::Status;
using media_library::Track;
using media_library::TrackBatchItem;
using media_library::TrackRef;

// ---- 目录用的内存歌单存储 ------------------------------------------------

class MemoryStore final : public playlist::IPlaylistStore {
public:
  std::optional<playlist::StoredPlaylist> stored;
  int update_calls = 0;
  mutable int get_calls = 0;

  Status load() override { return Status::success(); }
  Result<std::vector<playlist::StoredPlaylist>> list() const override {
    std::vector<playlist::StoredPlaylist> out;
    if (stored.has_value()) {
      out.push_back(*stored);
    }
    return Result<std::vector<playlist::StoredPlaylist>>::success(std::move(out));
  }
  Result<playlist::StoredPlaylist> get(const std::string &id) const override {
    ++get_calls;
    if (!stored.has_value() || stored->id != id) {
      return Result<playlist::StoredPlaylist>::failure(
          Error::make(ErrorCode::NotFound, "playlist not found"));
    }
    return Result<playlist::StoredPlaylist>::success(*stored);
  }
  Result<playlist::StoredPlaylist>
  create(const std::string &name, const std::string &description) override {
    playlist::StoredPlaylist created;
    created.id = "pid";
    created.name = name;
    created.description = description;
    stored = created;
    return Result<playlist::StoredPlaylist>::success(created);
  }
  Result<playlist::StoredPlaylist> rename(const std::string &id,
                                          const std::string &name) override {
    if (!stored.has_value() || stored->id != id) {
      return Result<playlist::StoredPlaylist>::failure(
          Error::make(ErrorCode::NotFound, "playlist not found"));
    }
    stored->name = name;
    return Result<playlist::StoredPlaylist>::success(*stored);
  }
  Status remove(const std::string &) override {
    stored.reset();
    return Status::success();
  }
  Result<playlist::StoredPlaylist>
  add_songs(const std::string &id, const std::vector<playlist::StoredSong> &songs,
            std::optional<std::size_t>) override {
    if (!stored.has_value() || stored->id != id) {
      return Result<playlist::StoredPlaylist>::failure(
          Error::make(ErrorCode::NotFound, "playlist not found"));
    }
    for (const auto &song : songs) {
      stored->songs.push_back(song);
    }
    return Result<playlist::StoredPlaylist>::success(*stored);
  }
  Result<playlist::StoredPlaylist>
  remove_songs(const std::string &id,
               const std::vector<std::size_t> &indices) override {
    if (!stored.has_value() || stored->id != id) {
      return Result<playlist::StoredPlaylist>::failure(
          Error::make(ErrorCode::NotFound, "playlist not found"));
    }
    for (auto it = indices.rbegin(); it != indices.rend(); ++it) {
      if (*it >= stored->songs.size()) {
        return Result<playlist::StoredPlaylist>::failure(
            Error::make(ErrorCode::InvalidRequest, "index out of range"));
      }
      stored->songs.erase(stored->songs.begin() +
                          static_cast<std::ptrdiff_t>(*it));
    }
    return Result<playlist::StoredPlaylist>::success(*stored);
  }
  Result<playlist::StoredPlaylist> move_song(const std::string &id,
                                             std::size_t, std::size_t) override {
    if (!stored.has_value() || stored->id != id) {
      return Result<playlist::StoredPlaylist>::failure(
          Error::make(ErrorCode::NotFound, "playlist not found"));
    }
    return Result<playlist::StoredPlaylist>::success(*stored);
  }
  Result<playlist::StoredPlaylist> clear(const std::string &id) override {
    if (!stored.has_value() || stored->id != id) {
      return Result<playlist::StoredPlaylist>::failure(
          Error::make(ErrorCode::NotFound, "playlist not found"));
    }
    stored->songs.clear();
    return Result<playlist::StoredPlaylist>::success(*stored);
  }
  Result<playlist::StoredPlaylist>
  update(const std::string &id, const playlist::PlaylistUpdate &change) override {
    ++update_calls;
    if (!stored.has_value() || stored->id != id) {
      return Result<playlist::StoredPlaylist>::failure(
          Error::make(ErrorCode::NotFound, "playlist not found"));
    }
    if (change.name.has_value()) {
      stored->name = *change.name;
    }
    if (change.description.has_value()) {
      stored->description = *change.description;
    }
    if (change.replace_songs.has_value()) {
      stored->songs = *change.replace_songs;
    }
    for (auto it = change.remove_indices.rbegin();
         it != change.remove_indices.rend(); ++it) {
      if (*it < stored->songs.size()) {
        stored->songs.erase(stored->songs.begin() +
                            static_cast<std::ptrdiff_t>(*it));
      }
    }
    for (const auto &song : change.add_songs) {
      stored->songs.push_back(song);
    }
    return Result<playlist::StoredPlaylist>::success(*stored);
  }
};

// ---- 提供 CatalogReader 的最小库 -----------------------------------------

class FakeCatalogReader final : public CatalogReader {
public:
  using Handler = std::function<Result<std::vector<TrackBatchItem>>(
      const std::vector<TrackRef> &)>;

  Handler handler;
  std::vector<std::vector<TrackRef>> calls;

  Result<std::vector<TrackBatchItem>>
  get_tracks(const std::vector<TrackRef> &refs,
             const CallContext &) override {
    calls.push_back(refs);
    if (!handler) {
      return Result<std::vector<TrackBatchItem>>::failure(
          Error::make(ErrorCode::Unsupported, "no batch handler"));
    }
    return handler(refs);
  }

  Result<Album> get_album(const media_library::AlbumRef &,
                          const CallContext &) override {
    return Result<Album>::failure(
        Error::make(ErrorCode::Unsupported, "not used"));
  }
  Result<Artist> get_artist(const media_library::ArtistRef &,
                            const CallContext &) override {
    return Result<Artist>::failure(
        Error::make(ErrorCode::Unsupported, "not used"));
  }
  Result<Page<Track>> list_album_tracks(const media_library::AlbumRef &,
                                        const PageRequest &,
                                        const CallContext &) override {
    return Result<Page<Track>>::failure(
        Error::make(ErrorCode::Unsupported, "not used"));
  }
  Result<Page<Album>> list_artist_albums(const media_library::ArtistRef &,
                                         const PageRequest &,
                                         const CallContext &) override {
    return Result<Page<Album>>::failure(
        Error::make(ErrorCode::Unsupported, "not used"));
  }
};

class BatchLibrary final : public Library,
                           public std::enable_shared_from_this<BatchLibrary> {
public:
  explicit BatchLibrary(std::string id) : id_(std::move(id)) {
    CapabilityState state;
    state.id = CapabilityId::CatalogRead;
    state.supported = true;
    state.available = true;
    caps_.items.push_back(state);
    reader_ = std::make_shared<FakeCatalogReader>();
  }

  void initialize() { register_capability<CatalogReader>(reader_); }

  LibraryIdentity identity() const override {
    return LibraryIdentity{id_, id_, "test"};
  }
  CapabilitySet capabilities() const override { return caps_; }
  void close() noexcept override {}

  FakeCatalogReader &reader() { return *reader_; }

private:
  std::string id_;
  CapabilitySet caps_;
  std::shared_ptr<FakeCatalogReader> reader_;
};

class NullLinks final : public EntityLinkResolver {
public:
  Result<EntityLinkView> find_link(const media_library::SourceRef &,
                                   const CallContext &) const override {
    return Result<EntityLinkView>::failure(
        Error::make(ErrorCode::NotFound, "no link"));
  }
  Result<std::vector<LinkedRef>>
  refs_of(const media_library::SourceRef &,
          const CallContext &) const override {
    return Result<std::vector<LinkedRef>>::success({});
  }
  Result<LinkOverrides>
  overrides_of(const media_library::SourceRef &,
               const CallContext &) const override {
    return Result<LinkOverrides>::success(LinkOverrides{});
  }
  Result<std::vector<EntityLinkSummary>>
  list_links(std::optional<EntityType>, int, int,
             const CallContext &) const override {
    return Result<std::vector<EntityLinkSummary>>::success({});
  }
  Status link(const media_library::SourceRef &, const media_library::SourceRef &,
              const CallContext &) override {
    return Status::success();
  }
  Status remove_ref(const media_library::SourceRef &,
                    const CallContext &) override {
    return Status::success();
  }
  Status delete_link(const media_library::SourceRef &,
                     const CallContext &) override {
    return Status::success();
  }
  Status set_overrides(const media_library::SourceRef &, const LinkOverrides &,
                       const CallContext &) override {
    return Status::success();
  }
  Status clear_overrides(const media_library::SourceRef &, Aspect,
                         const CallContext &) override {
    return Status::success();
  }
  std::vector<std::string> effective_order(const media_library::SourceRef &,
                                           Aspect) const override {
    return {};
  }
};

class NullAspectPriority final : public AspectPriority {
public:
  std::vector<std::string> order(Aspect) const override { return {}; }
  Status set_order(Aspect, std::vector<std::string>) override {
    return Status::success();
  }
};

TrackRef trackRef(const std::string &library_id, const std::string &entity_id) {
  return TrackRef{library_id, EntityType::Track, entity_id};
}

Track makeLiveTrack(const TrackRef &ref) {
  Track track;
  track.ref = ref;
  track.title = "live:" + ref.entity_id;
  return track;
}

TrackBatchItem successItem(const TrackRef &ref) {
  return TrackBatchItem::success(makeLiveTrack(ref));
}

PlaylistRef globalPlaylistRef() {
  return PlaylistRef{"", EntityType::Playlist, "pid"};
}

struct Env {
  std::shared_ptr<LibraryRegistry> registry = make_library_registry();
  std::shared_ptr<BatchLibrary> library;
  std::shared_ptr<MemoryStore> store = std::make_shared<MemoryStore>();
  std::shared_ptr<IPlaylistDirectory> directory;

  void build() {
    library = std::make_shared<BatchLibrary>("a");
    library->initialize();
    LibraryRegistration registration;
    registration.library_id = "a";
    registration.display_name = "A";
    EXPECT_TRUE(registry->add(library, registration).ok());
    auto router = make_router(registry, std::make_shared<NullLinks>(),
                              std::make_shared<NullAspectPriority>(),
                              make_memory_aggregate_priority());
    directory = make_playlist_directory(registry, store,
                                        make_media_router(router));
  }
};

TEST(PlaylistDirectoryBatchTest, WritePathFailsWholeWhenAnyTrackUnresolved) {
  Env env;
  env.store->stored = playlist::StoredPlaylist{"pid", "p", "", "", {}};
  env.build();

  env.library->reader().handler = [](const std::vector<TrackRef> &refs) {
    std::vector<TrackBatchItem> out;
    out.push_back(successItem(refs[0]));
    out.push_back(TrackBatchItem::failure(
        Error::make(ErrorCode::NotFound, "track missing")));
    return Result<std::vector<TrackBatchItem>>::success(std::move(out));
  };

  PlaylistEdit edit;
  edit.add_tracks = {trackRef("a", "1"), trackRef("a", "2")};
  const auto result =
      env.directory->update_playlist(globalPlaylistRef(), edit, CallContext{});

  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, ErrorCode::NotFound);
  EXPECT_EQ(env.store->update_calls, 0);
  EXPECT_TRUE(env.store->stored->songs.empty());
}

TEST(PlaylistDirectoryBatchTest, WritePathPersistsAllWhenBatchSucceeds) {
  Env env;
  env.store->stored = playlist::StoredPlaylist{"pid", "p", "", "", {}};
  env.build();

  env.library->reader().handler = [](const std::vector<TrackRef> &refs) {
    std::vector<TrackBatchItem> out;
    for (const TrackRef &ref : refs) {
      out.push_back(successItem(ref));
    }
    return Result<std::vector<TrackBatchItem>>::success(std::move(out));
  };

  PlaylistEdit edit;
  edit.add_tracks = {trackRef("a", "1"), trackRef("a", "2")};
  const auto result =
      env.directory->update_playlist(globalPlaylistRef(), edit, CallContext{});

  ASSERT_TRUE(result.ok()) << result.error().message;
  EXPECT_EQ(env.store->update_calls, 1);
  ASSERT_EQ(env.store->stored->songs.size(), 2u);
  EXPECT_EQ(env.store->stored->songs[0].ref.entity_id, "1");
  EXPECT_EQ(env.store->stored->songs[1].ref.entity_id, "2");
  ASSERT_EQ(result.value().value.tracks.size(), 2u);
}

TEST(PlaylistDirectoryBatchTest, LoadGlobalUsesLiveThenFallsBackToSnapshot) {
  Env env;
  playlist::StoredPlaylist stored;
  stored.id = "pid";
  stored.name = "p";
  playlist::StoredSong first;
  first.ref = trackRef("a", "1");
  first.title = "snapshot:1";
  playlist::StoredSong second;
  second.ref = trackRef("a", "2");
  second.title = "snapshot:2";
  stored.songs = {first, second};
  env.store->stored = stored;
  env.build();

  env.library->reader().handler = [](const std::vector<TrackRef> &refs) {
    std::vector<TrackBatchItem> out;
    out.push_back(successItem(refs[0]));
    out.push_back(TrackBatchItem::failure(
        Error::make(ErrorCode::ProviderUnavailable, "upstream hiccup")));
    return Result<std::vector<TrackBatchItem>>::success(std::move(out));
  };

  const auto result =
      env.directory->get_playlist(globalPlaylistRef(), CallContext{});

  ASSERT_TRUE(result.ok()) << result.error().message;
  ASSERT_EQ(result.value().value.tracks.size(), 2u);
  EXPECT_EQ(result.value().value.tracks[0].title, "live:1");
  EXPECT_EQ(result.value().value.tracks[1].title, "snapshot:2");
  ASSERT_EQ(env.library->reader().calls.size(), 1u);
}

} // namespace
