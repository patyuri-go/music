// PlaylistDirectory::update_playlist 对库内歌单的组合更新测试。
//
// 用 stub Library + PlaylistWriter/PlaylistReader 验证：
//   * 字段拆分与调用顺序（删曲 -> 加曲 -> 改名 -> 改描述）
//   * replace_tracks 在任何修改前拒绝
//   * 空 edit 走读路径，不占写名额
//   * 空 name 在任何修改前拒绝
//   * 中途失败立即停止，保留错误码并提示部分修改可能已生效

#include "core/error.h"
#include "media/domain.h"
#include "media/library.h"
#include "media/registry.h"
#include "routing/playlist_directory.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace media_library {
namespace {

Track makeTrack(const std::string &id) {
  Track track;
  track.ref = TrackRef{"stub", EntityType::Track, id};
  track.title = "track " + id;
  return track;
}

class StubLibrary : public Library,
                    public PlaylistReader,
                    public PlaylistWriter,
                    public std::enable_shared_from_this<StubLibrary> {
public:
  StubLibrary() {
    playlist_.ref = PlaylistRef{"stub", EntityType::Playlist, "1"};
    playlist_.name = "original";
    playlist_.description = "original description";
    playlist_.tracks = {makeTrack("1"), makeTrack("2")};
  }

  void initialize() {
    register_capability<PlaylistReader>(shared_from_this());
    register_capability<PlaylistWriter>(shared_from_this());
  }

  LibraryIdentity identity() const override {
    return LibraryIdentity{"stub", "Stub", "test"};
  }

  CapabilitySet capabilities() const override {
    CapabilitySet set;
    set.items.push_back(CapabilityState{CapabilityId::PlaylistRead, true, true,
                                        std::nullopt, ""});
    set.items.push_back(CapabilityState{CapabilityId::PlaylistWrite, true, true,
                                        std::nullopt, ""});
    return set;
  }

  void close() noexcept override {}

  Result<Page<Playlist>> list_playlists(const PageRequest &,
                                        const CallContext &) override {
    Page<Playlist> page;
    page.items.push_back(playlist_);
    return Result<Page<Playlist>>::success(std::move(page));
  }

  Result<Playlist> get_playlist(const PlaylistRef &ref,
                                const CallContext &) override {
    if (!(ref == playlist_.ref)) {
      return Result<Playlist>::failure(
          Error::make(ErrorCode::NotFound, "playlist not found"));
    }
    return Result<Playlist>::success(playlist_);
  }

  Result<Playlist> create_playlist(const std::string &name,
                                   const std::string &description,
                                   const CallContext &) override {
    calls.push_back("create_playlist");
    playlist_.name = name;
    playlist_.description = description;
    playlist_.tracks.clear();
    return Result<Playlist>::success(playlist_);
  }

  Result<Playlist> rename_playlist(const PlaylistRef &,
                                   const std::string &name,
                                   const CallContext &) override {
    calls.push_back("rename_playlist");
    if (fail_on == "rename_playlist") {
      return Result<Playlist>::failure(failureError());
    }
    playlist_.name = name;
    return Result<Playlist>::success(playlist_);
  }

  Result<Playlist> update_description(const PlaylistRef &,
                                      const std::string &description,
                                      const CallContext &) override {
    calls.push_back("update_description");
    if (fail_on == "update_description") {
      return Result<Playlist>::failure(failureError());
    }
    playlist_.description = description;
    return Result<Playlist>::success(playlist_);
  }

  Status delete_playlist(const PlaylistRef &, const CallContext &) override {
    calls.push_back("delete_playlist");
    if (fail_on == "delete_playlist") {
      return Status::failure(failureError());
    }
    playlist_.tracks.clear();
    return Status::success();
  }

  Result<Playlist>
  add_tracks(const PlaylistRef &, const std::vector<TrackRef> &tracks,
             std::optional<std::size_t> position,
             const CallContext &) override {
    calls.push_back("add_tracks");
    last_add_position = position;
    if (fail_on == "add_tracks") {
      return Result<Playlist>::failure(failureError());
    }
    for (const TrackRef &ref : tracks) {
      Track track;
      track.ref = ref;
      track.title = "added " + ref.entity_id;
      playlist_.tracks.push_back(std::move(track));
    }
    return Result<Playlist>::success(playlist_);
  }

  Result<Playlist>
  remove_tracks(const PlaylistRef &, const std::vector<std::size_t> &indices,
                const CallContext &) override {
    calls.push_back("remove_tracks");
    last_remove_indices = indices;
    if (fail_on == "remove_tracks") {
      return Result<Playlist>::failure(failureError());
    }
    for (auto it = indices.rbegin(); it != indices.rend(); ++it) {
      if (*it >= playlist_.tracks.size()) {
        return Result<Playlist>::failure(
            Error::make(ErrorCode::InvalidRequest, "index out of range"));
      }
      playlist_.tracks.erase(playlist_.tracks.begin() +
                             static_cast<std::ptrdiff_t>(*it));
    }
    return Result<Playlist>::success(playlist_);
  }

  Result<Playlist> move_track(const PlaylistRef &, std::size_t,
                              std::size_t, const CallContext &) override {
    calls.push_back("move_track");
    if (fail_on == "move_track") {
      return Result<Playlist>::failure(failureError());
    }
    return Result<Playlist>::success(playlist_);
  }

  Result<Playlist> clear_playlist(const PlaylistRef &,
                                  const CallContext &) override {
    calls.push_back("clear_playlist");
    if (fail_on == "clear_playlist") {
      return Result<Playlist>::failure(failureError());
    }
    playlist_.tracks.clear();
    return Result<Playlist>::success(playlist_);
  }

  const Playlist &playlist() const { return playlist_; }

  std::vector<std::string> calls;
  std::string fail_on;
  ErrorCode fail_code = ErrorCode::ProviderUnavailable;
  std::optional<std::size_t> last_add_position;
  std::vector<std::size_t> last_remove_indices;

private:
  Error failureError() const {
    return Error::make(fail_code, "injected " + fail_on + " failure");
  }

  Playlist playlist_;
};

class PlaylistDirectoryWriteTest : public ::testing::Test {
protected:
  void SetUp() override {
    library_ = std::make_shared<StubLibrary>();
    library_->initialize();

    registry_ = make_library_registry();
    LibraryRegistration registration;
    registration.library_id = "stub";
    registration.display_name = "Stub";
    registration.platform = PlatformKind::Other;
    ASSERT_TRUE(registry_->add(library_, registration).ok());

    directory_ = make_playlist_directory(registry_, nullptr);
  }

  std::shared_ptr<StubLibrary> library_;
  std::shared_ptr<LibraryRegistry> registry_;
  std::shared_ptr<IPlaylistDirectory> directory_;
};

TEST_F(PlaylistDirectoryWriteTest, ComposesLibraryUpdateInOrder) {
  PlaylistEdit edit;
  edit.name = "new name";
  edit.description = "new description";
  edit.add_tracks = {TrackRef{"stub", EntityType::Track, "3"}};
  edit.remove_indices = {0};

  const auto result =
      directory_->update_playlist(library_->playlist().ref, edit, CallContext{});

  ASSERT_TRUE(result.ok()) << result.error().message;
  EXPECT_EQ(library_->calls,
            (std::vector<std::string>{"remove_tracks", "add_tracks",
                                      "rename_playlist", "update_description"}));
  EXPECT_EQ(result.value().value.name, "new name");
  EXPECT_EQ(result.value().value.description, "new description");
  ASSERT_EQ(result.value().value.tracks.size(), 2u);
  EXPECT_EQ(result.value().value.tracks[0].ref.entity_id, "2");
  EXPECT_EQ(result.value().value.tracks[1].ref.entity_id, "3");
  EXPECT_EQ(result.value().origin.library_id, "stub");
  EXPECT_FALSE(library_->last_add_position.has_value());
  EXPECT_EQ(library_->last_remove_indices,
            (std::vector<std::size_t>{0}));
}

TEST_F(PlaylistDirectoryWriteTest, RejectsReplaceTracksBeforeAnyWrite) {
  PlaylistEdit edit;
  edit.replace_tracks = std::vector<TrackRef>{};

  const auto result =
      directory_->update_playlist(library_->playlist().ref, edit, CallContext{});

  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, ErrorCode::Unsupported);
  EXPECT_EQ(result.error().library_id, "stub");
  EXPECT_TRUE(library_->calls.empty());
}

TEST_F(PlaylistDirectoryWriteTest, EmptyEditReturnsCurrentSnapshot) {
  const auto result = directory_->update_playlist(
      library_->playlist().ref, PlaylistEdit{}, CallContext{});

  ASSERT_TRUE(result.ok()) << result.error().message;
  EXPECT_TRUE(library_->calls.empty());
  EXPECT_EQ(result.value().value.name, "original");
  EXPECT_EQ(result.value().value.description, "original description");
  EXPECT_EQ(result.value().value.tracks.size(), 2u);
  EXPECT_EQ(result.value().origin.library_id, "stub");
}

TEST_F(PlaylistDirectoryWriteTest, RejectsEmptyNameBeforeAnyWrite) {
  PlaylistEdit edit;
  edit.name = "";

  const auto result =
      directory_->update_playlist(library_->playlist().ref, edit, CallContext{});

  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, ErrorCode::InvalidRequest);
  EXPECT_EQ(result.error().library_id, "stub");
  EXPECT_TRUE(library_->calls.empty());
}

TEST_F(PlaylistDirectoryWriteTest, StopsAtFirstFailureAndPreservesErrorCode) {
  library_->fail_on = "add_tracks";
  library_->fail_code = ErrorCode::RateLimited;

  PlaylistEdit edit;
  edit.remove_indices = {0};
  edit.add_tracks = {TrackRef{"stub", EntityType::Track, "3"}};
  edit.name = "must not be applied";

  const auto result =
      directory_->update_playlist(library_->playlist().ref, edit, CallContext{});

  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, ErrorCode::RateLimited);
  EXPECT_EQ(result.error().library_id, "stub");
  EXPECT_EQ(library_->calls,
            (std::vector<std::string>{"remove_tracks", "add_tracks"}));
  EXPECT_NE(result.error().message.find("追加曲目失败"), std::string::npos);
  EXPECT_NE(result.error().message.find("前面的修改可能已生效"),
            std::string::npos);
}

TEST_F(PlaylistDirectoryWriteTest, DescriptionOnlyUpdateCanClearDescription) {
  PlaylistEdit edit;
  edit.description = "";

  const auto result =
      directory_->update_playlist(library_->playlist().ref, edit, CallContext{});

  ASSERT_TRUE(result.ok()) << result.error().message;
  EXPECT_EQ(library_->calls,
            (std::vector<std::string>{"update_description"}));
  EXPECT_EQ(result.value().value.description, "");
}

} // namespace
} // namespace media_library
