// 多来源路由（media_library::Router）的纯单元测试。
//
// 只压 Aspect::Stream：其他方面要连带实现 CatalogReader / LyricsProvider
// 等整套接口，和本层关心的「候选生成 + 优先级 + 回退」没有关系。
//
// 不读 config.json、不连数据库、不访问网络：registry 用内存实现，
// EntityLinkResolver 与 AspectPriority 用下面的假实现。

#include "core/error.h"
#include "media/library.h"
#include "media/registry.h"
#include "routing/media_router.h"
#include "routing/router.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace {

using media_library::ArtworkBytes;
using media_library::ArtworkProvider;
using media_library::ArtworkRef;
using media_library::Aspect;
using media_library::AspectPriority;
using media_library::CallContext;
using media_library::capability_name;
using media_library::CapabilityId;
using media_library::CapabilitySet;
using media_library::CapabilityState;
using media_library::EntityLinkResolver;
using media_library::EntityLinkSummary;
using media_library::EntityLinkView;
using media_library::EntityType;
using media_library::Error;
using media_library::ErrorCode;
using media_library::Library;
using media_library::LibraryIdentity;
using media_library::LibraryRegistration;
using media_library::LibraryRegistry;
using media_library::LinkOverrides;
using media_library::LinkedRef;
using media_library::make_library_registry;
using media_library::make_memory_aggregate_priority;
using media_library::make_router;
using media_library::Page;
using media_library::PageRequest;
using media_library::Playlist;
using media_library::PlaylistReader;
using media_library::PlaylistRef;
using media_library::Result;
using media_library::Router;
using media_library::SourceRef;
using media_library::ResolvedStream;
using media_library::Status;
using media_library::StreamIntent;
using media_library::StreamResolver;
using media_library::TrackRef;

// ---- 假实现 ---------------------------------------------------------------

// 只用于验证“OpenStream 的库必须自己 prepare()”这条契约。
class FakeByteStream final : public musicd::io::IByteReader,
                             public musicd::io::IStreamMetadata,
                             public musicd::io::ISeekableReader {
public:
  musicd::io::StreamInfo info() const override {
    musicd::io::StreamInfo info;
    info.mime_type = "audio/wav";
    info.size_bytes = 1234;
    info.seekable = true;
    return info;
  }
  musicd::Status prepare() override {
    ++prepare_calls;
    return musicd::Status::success();
  }
  Result<std::size_t, musicd::io::ByteIoError>
  read(musicd::io::ByteSpan) override {
    return Result<std::size_t, musicd::io::ByteIoError>::success(0);
  }
  Result<void, musicd::io::ByteIoError> seek(std::int64_t) override {
    return Result<void, musicd::io::ByteIoError>::success();
  }

  int prepare_calls = 0;
};

// 结果由 std::function 决定，测试里逐例替换；同时记录调用过的 library_id。
class FakeStreamResolver final : public StreamResolver {
public:
  std::function<Result<ResolvedStream>(const TrackRef &, StreamIntent)>
      stream_handler;
  std::vector<std::string> calls;
  std::vector<StreamIntent> intents;

  Result<ResolvedStream>
  resolve_playback(const TrackRef &ref, StreamIntent intent,
                   const CallContext &) override {
    calls.push_back(ref.library_id);
    intents.push_back(intent);
    if (!stream_handler) {
      return Result<ResolvedStream>::failure(
          Error::make(ErrorCode::Unsupported, "no stream handler"));
    }
    return stream_handler(ref, intent);
  }
};

class FakeArtworkProvider final : public ArtworkProvider {
public:
  std::function<Result<ArtworkRef>(const SourceRef &)> handler;
  std::vector<std::string> calls;

  Result<ArtworkRef> get_artwork(const SourceRef &owner,
                                 const CallContext &) override {
    calls.push_back(owner.library_id);
    if (!handler) {
      return Result<ArtworkRef>::failure(
          Error::make(ErrorCode::NotFound, "no artwork handler"));
    }
    return handler(owner);
  }
};

class FakeArtworkBytes final : public ArtworkBytes {
public:
  std::function<Result<ResolvedStream>(const ArtworkRef &, StreamIntent)>
      handler;
  std::vector<std::string> calls;
  std::vector<StreamIntent> intents;

  Result<ResolvedStream>
  artwork_location(const ArtworkRef &ref, StreamIntent intent,
                   const CallContext &) override {
    calls.push_back(ref.owner.library_id);
    intents.push_back(intent);
    if (!handler) {
      return Result<ResolvedStream>::failure(
          Error::make(ErrorCode::NotFound, "no artwork bytes handler"));
    }
    return handler(ref, intent);
  }
};

class FakePlaylistReader final : public PlaylistReader {
public:
  std::function<Result<ResolvedStream>(const PlaylistRef &, StreamIntent)>
      handler;
  std::vector<std::string> calls;
  std::vector<StreamIntent> intents;

  Result<Page<Playlist>> list_playlists(const PageRequest &,
                                        const CallContext &) override {
    return Result<Page<Playlist>>::failure(
        Error::make(ErrorCode::Unsupported, "not used"));
  }
  Result<Playlist> get_playlist(const PlaylistRef &,
                                const CallContext &) override {
    return Result<Playlist>::failure(
        Error::make(ErrorCode::Unsupported, "not used"));
  }
};

class FakeLibrary final : public Library {
public:
  FakeLibrary(std::string id, std::vector<CapabilityId> supported,
              bool with_artwork = true)
      : id_(std::move(id)) {
    for (const CapabilityId id : supported) {
      CapabilityState state;
      state.id = id;
      state.supported = true;
      state.available = true;
      caps_.items.push_back(state);
    }
    resolver_ = std::make_shared<FakeStreamResolver>();
    register_capability<StreamResolver>(resolver_);
    playlist_reader_ = std::make_shared<FakePlaylistReader>();
    register_capability<PlaylistReader>(playlist_reader_);
    if (with_artwork) {
      artwork_provider_ = std::make_shared<FakeArtworkProvider>();
      artwork_bytes_ = std::make_shared<FakeArtworkBytes>();
      register_capability<ArtworkProvider>(artwork_provider_);
      register_capability<ArtworkBytes>(artwork_bytes_);
    }
  }

  LibraryIdentity identity() const override {
    return LibraryIdentity{id_, id_, "local"};
  }
  CapabilitySet capabilities() const override { return caps_; }
  void close() noexcept override {}

  FakeStreamResolver &resolver() { return *resolver_; }
  FakeArtworkProvider &artwork_provider() { return *artwork_provider_; }
  FakeArtworkBytes &artwork_bytes() { return *artwork_bytes_; }
  FakePlaylistReader &playlist_reader() { return *playlist_reader_; }

private:
  std::string id_;
  CapabilitySet caps_;
  std::shared_ptr<FakeStreamResolver> resolver_;
  std::shared_ptr<FakeArtworkProvider> artwork_provider_;
  std::shared_ptr<FakeArtworkBytes> artwork_bytes_;
  std::shared_ptr<FakePlaylistReader> playlist_reader_;
};

// 默认「有链接」：成员与排序都由测试填。has_link=false 模拟查不到映射，
// 路由应退化为单源。
class FakeLinks final : public EntityLinkResolver {
public:
  bool has_link = true;
  std::vector<SourceRef> members;
  std::vector<std::string> order;

  Result<EntityLinkView> find_link(const SourceRef &ref,
                                   const CallContext &) const override {
    if (!has_link) {
      return Result<EntityLinkView>::failure(
          Error::make(ErrorCode::NotFound, "no link"));
    }
    EntityLinkView view;
    view.entity_type = ref.entity_type;
    for (const SourceRef &member : members) {
      view.refs.push_back(LinkedRef{member, "exact", true});
    }
    return Result<EntityLinkView>::success(std::move(view));
  }

  Result<std::vector<LinkedRef>> refs_of(const SourceRef &,
                                         const CallContext &) const override {
    std::vector<LinkedRef> out;
    for (const SourceRef &member : members) {
      out.push_back(LinkedRef{member, "exact", true});
    }
    return Result<std::vector<LinkedRef>>::success(std::move(out));
  }

  Result<LinkOverrides> overrides_of(const SourceRef &,
                                     const CallContext &) const override {
    return Result<LinkOverrides>::success(LinkOverrides{});
  }

  Result<std::vector<EntityLinkSummary>>
  list_links(std::optional<EntityType>, int, int,
             const CallContext &) const override {
    return Result<std::vector<EntityLinkSummary>>::success({});
  }

  Status link(const SourceRef &, const SourceRef &,
              const CallContext &) override {
    return Status::success();
  }
  Status remove_ref(const SourceRef &, const CallContext &) override {
    return Status::success();
  }
  Status delete_link(const SourceRef &, const CallContext &) override {
    return Status::success();
  }
  Status set_overrides(const SourceRef &, const LinkOverrides &,
                       const CallContext &) override {
    return Status::success();
  }
  Status clear_overrides(const SourceRef &, Aspect,
                         const CallContext &) override {
    return Status::success();
  }

  std::vector<std::string> effective_order(const SourceRef &,
                                           Aspect) const override {
    return order;
  }
};

// AspectPriority 用不到：候选顺序由链接的 effective_order 决定。
class FakeAspectPriority final : public AspectPriority {
public:
  std::vector<std::string> order(Aspect) const override { return {}; }
  Status set_order(Aspect, std::vector<std::string>) override {
    return Status::success();
  }
};

// ---- 装配辅助 -------------------------------------------------------------

TrackRef trackRef(const std::string &library_id, const std::string &entity_id) {
  return SourceRef{library_id, EntityType::Track, entity_id};
}



// OpenStream 的库必须自己探测；这里用一个假流记录 prepare() 次数。
Result<ResolvedStream> streamFor(const TrackRef &ref, StreamIntent intent,
                                 int *prepare_calls = nullptr) {
  ResolvedStream out;
  out.metadata.owner = ref;
  out.metadata.mime_type = "audio/wav";
  out.metadata.size_bytes = 1234;
  out.metadata.seekable = true;
  if (intent == StreamIntent::OpenStream) {
    auto stream = std::make_unique<FakeByteStream>();
    EXPECT_TRUE(stream->prepare().ok());
    if (prepare_calls != nullptr) {
      *prepare_calls = stream->prepare_calls;
    }
    out.stream = std::move(stream);
  }
  return Result<ResolvedStream>::success(std::move(out));
}

Result<ResolvedStream> streamFailWith(ErrorCode code) {
  return Result<ResolvedStream>::failure(Error::make(code, "stream test failure"));
}

std::shared_ptr<FakeLibrary> addLibrary(
    const std::shared_ptr<LibraryRegistry> &registry, const std::string &id,
    bool enabled = true,
    const std::vector<CapabilityId> &supported = {CapabilityId::StreamResolve},
    bool with_artwork = true) {
  auto library = std::make_shared<FakeLibrary>(id, supported, with_artwork);
  LibraryRegistration registration;
  registration.library_id = id;
  registration.display_name = id;
  registration.enabled = enabled;
  EXPECT_TRUE(registry->add(library, registration).ok()) << "register " << id;
  return library;
}

struct Env {
  std::shared_ptr<LibraryRegistry> registry = make_library_registry();
  std::shared_ptr<FakeLinks> links = std::make_shared<FakeLinks>();
  std::shared_ptr<Router> router;

  void build() {
    router = make_router(registry, links, std::make_shared<FakeAspectPriority>(),
                         make_memory_aggregate_priority());
  }
};

// ---- 用例 -----------------------------------------------------------------

// 1. 查不到映射时退化为单源，直接用调用方给的引用。
TEST(RouterTest, NoLinkDegradesToSingleSource) {
  Env env;
  addLibrary(env.registry, "local-main");
  env.links->has_link = false;
  env.build();

  const TrackRef ref = trackRef("local-main", "10");
  const std::vector<std::string> order = env.router->order_of(ref, Aspect::Stream);
  ASSERT_EQ(order.size(), 1u);
  EXPECT_EQ(order.front(), "local-main");

  const auto resolved = env.router->resolve(ref, Aspect::Stream, CallContext{});
  ASSERT_TRUE(resolved.ok());
  EXPECT_EQ(resolved.value().library_id, "local-main");
  EXPECT_EQ(resolved.value().entity_type, EntityType::Track);
  EXPECT_EQ(resolved.value().entity_id, "10");
}

// 2. 有链接时按 effective_order 排序，而不是按成员加入顺序。
TEST(RouterTest, LinkOrderFollowsEffectiveOrder) {
  Env env;
  addLibrary(env.registry, "local-main");
  addLibrary(env.registry, "netease-main");
  env.links->members = {trackRef("local-main", "10"),
                        trackRef("netease-main", "n-10")};
  env.links->order = {"netease-main", "local-main"};
  env.build();

  const TrackRef ref = trackRef("local-main", "10");
  const auto resolved = env.router->resolve(ref, Aspect::Stream, CallContext{});
  ASSERT_TRUE(resolved.ok());
  EXPECT_EQ(resolved.value().library_id, "netease-main");
  EXPECT_EQ(resolved.value().entity_id, "n-10");
}

// 3. 只有同 entity_type 的成员进同一个候选池。
TEST(RouterTest, CandidatesFilterByEntityType) {
  Env env;
  addLibrary(env.registry, "local-main");
  addLibrary(env.registry, "netease-main");
  env.links->members = {trackRef("local-main", "10"), trackRef("netease-main", "n-10"),
                        SourceRef{"netease-main", EntityType::Album, "b-1"}};
  env.links->order = {"netease-main", "local-main"};
  env.build();

  const auto resolved =
      env.router->resolve(trackRef("local-main", "10"), Aspect::Stream, CallContext{});
  ASSERT_TRUE(resolved.ok());
  EXPECT_EQ(resolved.value().entity_type, EntityType::Track);
  EXPECT_EQ(resolved.value().library_id, "netease-main");
}

// 4. Stream 只接受 Track：拿 Album 引用取流时没有候选。
TEST(RouterTest, StreamAspectRejectsAlbumReferences) {
  Env env;
  addLibrary(env.registry, "local-main");
  env.links->members = {SourceRef{"local-main", EntityType::Album, "2"}};
  env.links->order = {"local-main"};
  env.build();

  const auto result = env.router->resolve_playback(
      SourceRef{"local-main", EntityType::Album, "2"},
      StreamIntent::OpenStream, CallContext{});
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, ErrorCode::Unsupported);
}

// 5. 硬过滤：被禁用的库、没声明 StreamResolve 能力的库都不进候选。
TEST(RouterTest, DisabledAndUnsupportedLibrariesAreFiltered) {
  Env env;
  const auto local = addLibrary(env.registry, "local-main");
  local->resolver().stream_handler =
      [](const TrackRef &ref, StreamIntent intent) {
        return streamFor(ref, intent);
      };
  addLibrary(env.registry, "netease-main", /*enabled=*/false);
  addLibrary(env.registry, "other-main", /*enabled=*/true, {CapabilityId::CatalogRead});
  env.links->members = {trackRef("local-main", "10"),
                        trackRef("netease-main", "n-10"),
                        trackRef("other-main", "o-10")};
  env.links->order = {"netease-main", "other-main", "local-main"};
  env.build();

  const auto result =
      env.router->resolve_playback(trackRef("local-main", "10"),
                                   StreamIntent::OpenStream, CallContext{});
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(result.value().source.library_id, "local-main");
  // 只有一个可用候选，所以没有发生替换，也没有失败尝试。
  EXPECT_FALSE(result.value().substituted);
  ASSERT_EQ(result.value().attempts.size(), 1u);
}

// 6. 上游不可用会回退到下一个候选，并标记 substituted。
TEST(RouterTest, ProviderUnavailableFallsBackToNextCandidate) {
  Env env;
  const auto local = addLibrary(env.registry, "local-main");
  const auto remote = addLibrary(env.registry, "netease-main");
  local->resolver().stream_handler =
      [](const TrackRef &, StreamIntent) {
        return streamFailWith(ErrorCode::ProviderUnavailable);
      };
  remote->resolver().stream_handler =
      [](const TrackRef &ref, StreamIntent intent) {
        return streamFor(ref, intent);
      };
  env.links->members = {trackRef("local-main", "10"),
                        trackRef("netease-main", "n-10")};
  env.links->order = {"local-main", "netease-main"};
  env.build();

  const auto result =
      env.router->resolve_playback(trackRef("local-main", "10"),
                                   StreamIntent::OpenStream, CallContext{});
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(result.value().source.library_id, "netease-main");
  EXPECT_TRUE(result.value().substituted);
  ASSERT_EQ(result.value().attempts.size(), 2u);
  EXPECT_FALSE(result.value().attempts[0].ok);
  EXPECT_EQ(result.value().attempts[0].library_id, "local-main");
  ASSERT_TRUE(result.value().attempts[0].error.has_value());
  EXPECT_EQ(*result.value().attempts[0].error, ErrorCode::ProviderUnavailable);
  EXPECT_TRUE(result.value().attempts[1].ok);
  EXPECT_EQ(local->resolver().calls.size(), 1u);
  EXPECT_EQ(remote->resolver().calls.size(), 1u);
}

// 7. 权限错误不回退：换库也解决不了，直接失败。
TEST(RouterTest, PermissionDeniedDoesNotFallBack) {
  Env env;
  const auto local = addLibrary(env.registry, "local-main");
  const auto remote = addLibrary(env.registry, "netease-main");
  local->resolver().stream_handler =
      [](const TrackRef &, StreamIntent) {
        return streamFailWith(ErrorCode::PermissionDenied);
      };
  remote->resolver().stream_handler =
      [](const TrackRef &ref, StreamIntent intent) {
        return streamFor(ref, intent);
      };
  env.links->members = {trackRef("local-main", "10"),
                        trackRef("netease-main", "n-10")};
  env.links->order = {"local-main", "netease-main"};
  env.build();

  const auto result =
      env.router->resolve_playback(trackRef("local-main", "10"),
                                   StreamIntent::OpenStream, CallContext{});
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, ErrorCode::PermissionDenied);
  EXPECT_EQ(remote->resolver().calls.size(), 0u);
}

// 8. NotFound 会回退（跨库补齐既有语义，改动 should_fall_back 必须动这条）。
TEST(RouterTest, NotFoundFallsBackToNextCandidate) {
  Env env;
  const auto local = addLibrary(env.registry, "local-main");
  const auto remote = addLibrary(env.registry, "netease-main");
  local->resolver().stream_handler =
      [](const TrackRef &, StreamIntent) {
        return streamFailWith(ErrorCode::NotFound);
      };
  remote->resolver().stream_handler =
      [](const TrackRef &ref, StreamIntent intent) {
        return streamFor(ref, intent);
      };
  env.links->members = {trackRef("local-main", "10"),
                        trackRef("netease-main", "n-10")};
  env.links->order = {"local-main", "netease-main"};
  env.build();

  const auto result =
      env.router->resolve_playback(trackRef("local-main", "10"),
                                   StreamIntent::OpenStream, CallContext{});
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(result.value().source.library_id, "netease-main");
  EXPECT_TRUE(result.value().substituted);
  ASSERT_EQ(result.value().attempts.size(), 2u);
}

// 9. 候选为空时报 Unsupported，并把 library_id / capability 填全，
//    便于上层日志定位是哪个库缺哪个能力。
TEST(RouterTest, EmptyCandidatesReportUnsupportedWithContext) {
  Env env;
  addLibrary(env.registry, "local-main");
  env.links->members = {};  // 有链接视图，但没有同类型成员
  env.links->order = {"local-main"};
  env.build();

  const auto result =
      env.router->resolve_playback(trackRef("local-main", "10"),
                                   StreamIntent::OpenStream, CallContext{});
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, ErrorCode::Unsupported);
  EXPECT_EQ(result.error().library_id, "local-main");
  EXPECT_EQ(result.error().capability, capability_name(CapabilityId::StreamResolve));
}

// 10. order_of：无链接时返回自身库，有链接时返回链接的优先级。
TEST(RouterTest, OrderOfReflectsLinkOverrides) {
  Env env;
  addLibrary(env.registry, "local-main");
  addLibrary(env.registry, "netease-main");
  env.build();

  const TrackRef ref = trackRef("local-main", "10");
  env.links->has_link = false;
  const std::vector<std::string> single = env.router->order_of(ref, Aspect::Stream);
  ASSERT_EQ(single.size(), 1u);
  EXPECT_EQ(single.front(), "local-main");

  env.links->has_link = true;
  env.links->members = {ref, trackRef("netease-main", "n-10")};
  env.links->order = {"netease-main", "local-main"};
  const std::vector<std::string> linked =
      env.router->order_of(ref, Aspect::Stream);
  ASSERT_EQ(linked.size(), 2u);
  EXPECT_EQ(linked[0], "netease-main");
  EXPECT_EQ(linked[1], "local-main");
}

// 11. 候选最多 3 个：第 4 个库不会被尝试，即使它能出流。
TEST(RouterTest, CandidatesAreCappedAtThree) {
  Env env;
  std::vector<std::shared_ptr<FakeLibrary>> libraries;
  for (const std::string &id : {"lib-a", "lib-b", "lib-c", "lib-d"}) {
    auto library = addLibrary(env.registry, id);
    library->resolver().stream_handler =
        [](const TrackRef &, StreamIntent) {
          return streamFailWith(ErrorCode::ProviderUnavailable);
        };
    libraries.push_back(std::move(library));
  }
  // 第 4 个库本来能出流；候选被截断，所以它不该被调用。
  libraries[3]->resolver().stream_handler =
      [](const TrackRef &ref, StreamIntent intent) {
        return streamFor(ref, intent);
      };
  env.links->members = {trackRef("lib-a", "1"), trackRef("lib-b", "2"),
                        trackRef("lib-c", "3"), trackRef("lib-d", "4")};
  env.links->order = {"lib-a", "lib-b", "lib-c", "lib-d"};
  env.build();

  const auto result =
      env.router->resolve_playback(trackRef("lib-a", "1"),
                                   StreamIntent::OpenStream, CallContext{});
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, ErrorCode::ProviderUnavailable);
  for (std::size_t i = 0; i < 3; ++i) {
    EXPECT_EQ(libraries[i]->resolver().calls.size(), 1u) << "lib " << i;
  }
  EXPECT_EQ(libraries[3]->resolver().calls.size(), 0u);
}

// ---- 新流契约：StreamIntent / ResolvedStream ------------------------------

TEST(RouterTest, StreamMetadataOnlyReturnsNoStream) {
  Env env;
  const auto local = addLibrary(env.registry, "local-main");
  local->resolver().stream_handler = [](const TrackRef &ref, StreamIntent intent) {
    return streamFor(ref, intent);
  };
  env.links->members = {trackRef("local-main", "10")};
  env.links->order = {"local-main"};
  env.build();

  const auto result = env.router->resolve_playback(
      trackRef("local-main", "10"), StreamIntent::MetadataOnly, CallContext{});
  ASSERT_TRUE(result.ok()) << result.error().message;
  EXPECT_EQ(result.value().source.library_id, "local-main");
  EXPECT_EQ(result.value().value.metadata.owner.library_id, "local-main");
  EXPECT_EQ(result.value().value.metadata.mime_type, "audio/wav");
  EXPECT_EQ(result.value().value.metadata.size_bytes, 1234);
  EXPECT_EQ(result.value().value.stream, nullptr);
  ASSERT_EQ(local->resolver().intents.size(), 1u);
  EXPECT_EQ(static_cast<int>(local->resolver().intents[0]),
            static_cast<int>(StreamIntent::MetadataOnly));
}

TEST(RouterTest, StreamOpenReturnsPreparedStream) {
  Env env;
  const auto local = addLibrary(env.registry, "local-main");
  int prepare_calls = 0;
  local->resolver().stream_handler =
      [&prepare_calls](const TrackRef &ref, StreamIntent intent) {
        return streamFor(ref, intent, &prepare_calls);
      };
  env.links->members = {trackRef("local-main", "10")};
  env.links->order = {"local-main"};
  env.build();

  const auto result = env.router->resolve_playback(
      trackRef("local-main", "10"), StreamIntent::OpenStream, CallContext{});
  ASSERT_TRUE(result.ok()) << result.error().message;
  ASSERT_NE(result.value().value.stream, nullptr);
  EXPECT_EQ(prepare_calls, 1);
  ASSERT_EQ(local->resolver().intents.size(), 1u);
  EXPECT_EQ(static_cast<int>(local->resolver().intents[0]),
            static_cast<int>(StreamIntent::OpenStream));
}

TEST(RouterTest, StreamOpenProbeFailureFallsBackToNextCandidate) {
  Env env;
  const auto local = addLibrary(env.registry, "local-main");
  const auto remote = addLibrary(env.registry, "netease-main");
  local->resolver().stream_handler = [](const TrackRef &, StreamIntent) {
    return streamFailWith(ErrorCode::ProviderUnavailable);
  };
  remote->resolver().stream_handler = [](const TrackRef &ref, StreamIntent intent) {
    return streamFor(ref, intent);
  };
  env.links->members = {trackRef("local-main", "10"),
                        trackRef("netease-main", "n-10")};
  env.links->order = {"local-main", "netease-main"};
  env.build();

  const auto result = env.router->resolve_playback(
      trackRef("local-main", "10"), StreamIntent::OpenStream, CallContext{});
  ASSERT_TRUE(result.ok()) << result.error().message;
  EXPECT_EQ(result.value().source.library_id, "netease-main");
  EXPECT_TRUE(result.value().substituted);
  ASSERT_EQ(result.value().attempts.size(), 2u);
  EXPECT_FALSE(result.value().attempts[0].ok);
  EXPECT_EQ(*result.value().attempts[0].error,
            ErrorCode::ProviderUnavailable);
  EXPECT_TRUE(result.value().attempts[1].ok);
  ASSERT_EQ(local->resolver().intents.size(), 1u);
  ASSERT_EQ(remote->resolver().intents.size(), 1u);
}

// ---- 封面：artwork_location 直接合成 ResolvedStream ------------------------

Result<ResolvedStream> artworkStreamFor(const SourceRef &owner,
                                        StreamIntent intent,
                                        std::string mime = "image/jpeg",
                                        std::int64_t size = -1,
                                        int *prepare_calls = nullptr) {
  ResolvedStream out;
  out.metadata.owner = owner;
  out.metadata.mime_type = std::move(mime);
  out.metadata.size_bytes = size;
  out.metadata.seekable = true;
  if (intent == StreamIntent::OpenStream) {
    auto stream = std::make_unique<FakeByteStream>();
    EXPECT_TRUE(stream->prepare().ok());
    if (prepare_calls != nullptr) {
      *prepare_calls = stream->prepare_calls;
    }
    out.stream = std::move(stream);
  }
  return Result<ResolvedStream>::success(std::move(out));
}

Result<ResolvedStream> artworkStreamFailWith(ErrorCode code) {
  return Result<ResolvedStream>::failure(
      Error::make(code, "artwork stream test failure"));
}

// 12. MetadataOnly：只回元数据，不建流、不探测。
TEST(RouterTest, ArtworkMetadataOnlyReturnsNoStream) {
  Env env;
  const auto local =
      addLibrary(env.registry, "local-main", true, {CapabilityId::ArtworkRead});
  local->artwork_bytes().handler = [](const ArtworkRef &ref,
                                      StreamIntent intent) {
    return artworkStreamFor(ref.owner, intent, "image/jpeg", 1234);
  };
  const SourceRef owner{"local-main", EntityType::Album, "2"};
  env.links->members = {owner};
  env.links->order = {"local-main"};
  env.build();

  const auto result = env.router->resolve_artwork_source(
      ArtworkRef{owner}, StreamIntent::MetadataOnly, CallContext{});
  ASSERT_TRUE(result.ok()) << result.error().message;
  EXPECT_EQ(result.value().source.library_id, "local-main");
  EXPECT_FALSE(result.value().substituted);

  const ResolvedStream &resolved = result.value().value;
  EXPECT_EQ(resolved.metadata.owner, owner);
  EXPECT_EQ(resolved.metadata.mime_type, "image/jpeg");
  EXPECT_EQ(resolved.metadata.size_bytes, 1234);
  EXPECT_TRUE(resolved.metadata.seekable);
  EXPECT_EQ(resolved.stream, nullptr);
  ASSERT_EQ(local->artwork_bytes().intents.size(), 1u);
  EXPECT_EQ(static_cast<int>(local->artwork_bytes().intents[0]),
            static_cast<int>(StreamIntent::MetadataOnly));
}

// 16. OpenStream：库自己建流并探测，路由层只搬流。
TEST(RouterTest, ArtworkOpenReturnsPreparedStream) {
  Env env;
  const auto local =
      addLibrary(env.registry, "local-main", true, {CapabilityId::ArtworkRead});
  int prepare_calls = 0;
  local->artwork_bytes().handler = [&prepare_calls](const ArtworkRef &ref,
                                                    StreamIntent intent) {
    return artworkStreamFor(ref.owner, intent, "image/png", 4321,
                            &prepare_calls);
  };
  const SourceRef owner{"local-main", EntityType::Album, "2"};
  env.links->members = {owner};
  env.links->order = {"local-main"};
  env.build();

  const auto result = env.router->resolve_artwork_source(
      ArtworkRef{owner}, StreamIntent::OpenStream, CallContext{});
  ASSERT_TRUE(result.ok()) << result.error().message;
  EXPECT_FALSE(result.value().substituted);
  ASSERT_NE(result.value().value.stream, nullptr);
  EXPECT_EQ(prepare_calls, 1);
  EXPECT_EQ(result.value().value.metadata.mime_type, "image/png");
  EXPECT_EQ(result.value().value.metadata.size_bytes, 4321);
  ASSERT_EQ(local->artwork_bytes().intents.size(), 1u);
  EXPECT_EQ(static_cast<int>(local->artwork_bytes().intents[0]),
            static_cast<int>(StreamIntent::OpenStream));
}

// 12b. 请求尺寸随候选一起透传：换源只换 owner，宽高保留。
TEST(RouterTest, ArtworkSizeSurvivesCandidateSubstitution) {
  Env env;
  const auto local =
      addLibrary(env.registry, "local-main", true, {CapabilityId::ArtworkRead});
  const auto remote =
      addLibrary(env.registry, "netease-main", true, {CapabilityId::ArtworkRead});
  local->artwork_bytes().handler = [](const ArtworkRef &, StreamIntent) {
    return artworkStreamFailWith(ErrorCode::NotFound);
  };
  std::vector<ArtworkRef> seen;
  remote->artwork_bytes().handler = [&seen](const ArtworkRef &ref,
                                            StreamIntent intent) {
    seen.push_back(ref);
    return artworkStreamFor(ref.owner, intent);
  };
  const SourceRef owner{"local-main", EntityType::Album, "2"};
  const SourceRef remote_owner{"netease-main", EntityType::Album, "b-2"};
  env.links->members = {owner, remote_owner};
  env.links->order = {"local-main", "netease-main"};
  env.build();

  ArtworkRef request{owner};
  request.kind = "front";
  request.width = 300;
  request.height = 200;
  const auto result = env.router->resolve_artwork_source(
      request, StreamIntent::OpenStream, CallContext{});
  ASSERT_TRUE(result.ok()) << result.error().message;
  EXPECT_TRUE(result.value().substituted);
  ASSERT_EQ(seen.size(), 1u);
  EXPECT_EQ(seen[0].owner, remote_owner);
  EXPECT_EQ(seen[0].kind, "front");
  ASSERT_TRUE(seen[0].width.has_value());
  ASSERT_TRUE(seen[0].height.has_value());
  EXPECT_EQ(*seen[0].width, 300);
  EXPECT_EQ(*seen[0].height, 200);
}

// 13. 本地 artwork_location 返回 NotFound（典型：专辑有封面路径但没有
//     entity id）时换下一个库；远端成功返回自己的 ResolvedStream。
TEST(RouterTest, ArtworkStreamNotFoundFallsBackToNextCandidate) {
  Env env;
  const auto local =
      addLibrary(env.registry, "local-main", true, {CapabilityId::ArtworkRead});
  const auto remote =
      addLibrary(env.registry, "netease-main", true, {CapabilityId::ArtworkRead});
  local->artwork_bytes().handler = [](const ArtworkRef &, StreamIntent) {
    return artworkStreamFailWith(ErrorCode::NotFound);
  };
  remote->artwork_bytes().handler = [](const ArtworkRef &ref, StreamIntent intent) {
    return artworkStreamFor(ref.owner, intent, "image/jpeg", 4321);
  };
  const SourceRef owner{"local-main", EntityType::Album, "2"};
  const SourceRef remote_owner{"netease-main", EntityType::Album, "b-2"};
  env.links->members = {owner, remote_owner};
  env.links->order = {"local-main", "netease-main"};
  env.build();

  const auto result = env.router->resolve_artwork_source(
      ArtworkRef{owner}, StreamIntent::OpenStream, CallContext{});
  ASSERT_TRUE(result.ok()) << result.error().message;
  EXPECT_EQ(result.value().source.library_id, "netease-main");
  EXPECT_TRUE(result.value().substituted);
  ASSERT_EQ(result.value().attempts.size(), 2u);
  EXPECT_EQ(result.value().attempts[0].library_id, "local-main");
  ASSERT_TRUE(result.value().attempts[0].error.has_value());
  EXPECT_EQ(*result.value().attempts[0].error, ErrorCode::NotFound);

  const ResolvedStream &resolved = result.value().value;
  EXPECT_EQ(resolved.metadata.owner, remote_owner);
  EXPECT_EQ(resolved.metadata.mime_type, "image/jpeg");
  EXPECT_EQ(resolved.metadata.size_bytes, 4321);
  ASSERT_NE(resolved.stream, nullptr);
}

// 14. artwork_location 返回 ProviderUnavailable 时同样换源；字节路径不再
//     经过 get_artwork。
TEST(RouterTest, ArtworkBytesUnavailableFallsBackToNextCandidate) {
  Env env;
  const auto local =
      addLibrary(env.registry, "local-main", true, {CapabilityId::ArtworkRead});
  const auto remote =
      addLibrary(env.registry, "netease-main", true, {CapabilityId::ArtworkRead});
  local->artwork_bytes().handler = [](const ArtworkRef &, StreamIntent) {
    return artworkStreamFailWith(ErrorCode::ProviderUnavailable);
  };
  remote->artwork_bytes().handler = [](const ArtworkRef &ref, StreamIntent intent) {
    return artworkStreamFor(ref.owner, intent, "image/jpeg", 10);
  };
  const SourceRef owner{"local-main", EntityType::Album, "2"};
  const SourceRef remote_owner{"netease-main", EntityType::Album, "b-2"};
  env.links->members = {owner, remote_owner};
  env.links->order = {"local-main", "netease-main"};
  env.build();

  const auto result = env.router->resolve_artwork_source(
      ArtworkRef{owner}, StreamIntent::OpenStream, CallContext{});
  ASSERT_TRUE(result.ok()) << result.error().message;
  EXPECT_EQ(result.value().source.library_id, "netease-main");
  EXPECT_TRUE(result.value().substituted);
  ASSERT_EQ(result.value().attempts.size(), 2u);
  ASSERT_TRUE(result.value().attempts[0].error.has_value());
  EXPECT_EQ(*result.value().attempts[0].error, ErrorCode::ProviderUnavailable);
  EXPECT_TRUE(local->artwork_provider().calls.empty());
  EXPECT_TRUE(remote->artwork_provider().calls.empty());
  EXPECT_EQ(local->artwork_bytes().calls.size(), 1u);
  EXPECT_EQ(remote->artwork_bytes().calls.size(), 1u);
}

// 15. 库声明了 ArtworkRead 但没注册 ArtworkBytes：按可回退的
//     ProviderUnavailable 上报，不能报 Unsupported（后者不会触发换源）。
TEST(RouterTest, MissingArtworkCapabilityFallsBackAsProviderUnavailable) {
  Env env;
  addLibrary(env.registry, "local-main", true, {CapabilityId::ArtworkRead},
             /*with_artwork=*/false);
  const auto remote =
      addLibrary(env.registry, "netease-main", true, {CapabilityId::ArtworkRead});
  remote->artwork_bytes().handler = [](const ArtworkRef &ref, StreamIntent intent) {
    return artworkStreamFor(ref.owner, intent, "image/jpeg", 10);
  };
  const SourceRef owner{"local-main", EntityType::Album, "2"};
  const SourceRef remote_owner{"netease-main", EntityType::Album, "b-2"};
  env.links->members = {owner, remote_owner};
  env.links->order = {"local-main", "netease-main"};
  env.build();

  const auto result = env.router->resolve_artwork_source(
      ArtworkRef{owner}, StreamIntent::OpenStream, CallContext{});
  ASSERT_TRUE(result.ok()) << result.error().message;
  EXPECT_EQ(result.value().source.library_id, "netease-main");
  ASSERT_EQ(result.value().attempts.size(), 2u);
  ASSERT_TRUE(result.value().attempts[0].error.has_value());
  EXPECT_EQ(*result.value().attempts[0].error, ErrorCode::ProviderUnavailable);
}

// ---- 单源 resolve_stream_in ------------------------------------------------

// 17. 省略 library_id 时用 owner.library_id；不查链接、不回退，即使链接
//     把另一个库排在前面也不影响。
TEST(RouterTest, ResolveStreamInDefaultsToOwnerLibrary) {
  Env env;
  const auto local =
      addLibrary(env.registry, "local-main", true, {CapabilityId::ArtworkRead});
  local->artwork_bytes().handler = [](const ArtworkRef &ref,
                                      StreamIntent intent) {
    return artworkStreamFor(ref.owner, intent, "image/jpeg", 42);
  };
  const SourceRef owner{"local-main", EntityType::Playlist, "pl-1"};
  env.links->has_link = true;
  env.links->members = {
      SourceRef{"netease-main", EntityType::Playlist, "pl-9"}, owner};
  env.links->order = {"netease-main", "local-main"};
  env.build();

  const auto result = env.router->resolve_stream_in(
      owner, Aspect::Artwork, StreamIntent::OpenStream, CallContext{});
  ASSERT_TRUE(result.ok()) << result.error().message;
  EXPECT_EQ(result.value().source.library_id, "local-main");
  EXPECT_EQ(result.value().source.entity_type, EntityType::Playlist);
  EXPECT_EQ(result.value().source.entity_id, "pl-1");
  EXPECT_FALSE(result.value().substituted);
  ASSERT_EQ(result.value().attempts.size(), 1u);
  EXPECT_EQ(result.value().attempts[0].library_id, "local-main");
  EXPECT_TRUE(result.value().attempts[0].ok);
  EXPECT_EQ(result.value().value.metadata.owner, owner);
  EXPECT_EQ(result.value().value.metadata.size_bytes, 42);
}

// 18. 显式库优先：在指定库执行，owner 的实体字段原样传入；这不算换源。
TEST(RouterTest, ResolveStreamInExplicitLibraryKeepsOwnerEntity) {
  Env env;
  const auto local =
      addLibrary(env.registry, "local-main", true, {CapabilityId::ArtworkRead});
  local->artwork_bytes().handler = [](const ArtworkRef &, StreamIntent) {
    return artworkStreamFailWith(ErrorCode::Internal);
  };
  const auto remote =
      addLibrary(env.registry, "netease-main", true, {CapabilityId::ArtworkRead});
  std::optional<SourceRef> seen;
  remote->artwork_bytes().handler = [&seen](const ArtworkRef &ref,
                                            StreamIntent intent) {
    seen = ref.owner;
    return artworkStreamFor(ref.owner, intent, "image/jpeg", 7);
  };
  const SourceRef owner{"local-main", EntityType::Playlist, "pl-1"};
  env.build();

  const auto result = env.router->resolve_stream_in(
      owner, Aspect::Artwork, StreamIntent::MetadataOnly, CallContext{},
      "netease-main");
  ASSERT_TRUE(result.ok()) << result.error().message;
  EXPECT_EQ(result.value().source.library_id, "netease-main");
  EXPECT_EQ(result.value().source.entity_type, EntityType::Playlist);
  EXPECT_EQ(result.value().source.entity_id, "pl-1");
  EXPECT_FALSE(result.value().substituted);
  ASSERT_EQ(result.value().attempts.size(), 1u);
  EXPECT_EQ(result.value().attempts[0].library_id, "netease-main");
  EXPECT_TRUE(local->playlist_reader().calls.empty());
  ASSERT_TRUE(seen.has_value());
  EXPECT_EQ(seen->library_id, "netease-main");
  EXPECT_EQ(seen->entity_id, "pl-1");
}

// 19. 库不存在 -> NotFound（不是 InvalidRequest），便于上层统一映射。
TEST(RouterTest, ResolveStreamInUnknownLibraryIsNotFound) {
  Env env;
  addLibrary(env.registry, "local-main", true, {CapabilityId::ArtworkRead});
  env.build();

  const SourceRef owner{"ghost-main", EntityType::Playlist, "pl-1"};
  const auto result = env.router->resolve_stream_in(
      owner, Aspect::Artwork, StreamIntent::OpenStream, CallContext{});
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, ErrorCode::NotFound);
  EXPECT_EQ(result.error().library_id, "ghost-main");
}

// 20. aspect_accepts 硬过滤：歌单不能取音频流，直接 Unsupported。
TEST(RouterTest, ResolveStreamInRejectsPlaylistStreamAspect) {
  Env env;
  const auto local =
      addLibrary(env.registry, "local-main", true, {CapabilityId::ArtworkRead});
  env.build();

  const SourceRef owner{"local-main", EntityType::Playlist, "pl-1"};
  const auto result = env.router->resolve_stream_in(
      owner, Aspect::Stream, StreamIntent::OpenStream, CallContext{});
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, ErrorCode::Unsupported);
  EXPECT_TRUE(local->artwork_bytes().calls.empty());
  EXPECT_TRUE(local->resolver().calls.empty());
}

// 21. 门面信封：Origin.aspect 留空、substituted=false、chain 只有一跳。
TEST(MediaRouterTest, ResolveStreamInEnvelopeIsSingleSource) {
  Env env;
  const auto local =
      addLibrary(env.registry, "local-main", true, {CapabilityId::ArtworkRead});
  local->artwork_bytes().handler = [](const ArtworkRef &ref,
                                      StreamIntent intent) {
    return artworkStreamFor(ref.owner, intent, "image/jpeg", 3);
  };
  env.build();
  const std::shared_ptr<media_library::MediaRouter> router =
      media_library::make_media_router(env.router);

  const SourceRef owner{"local-main", EntityType::Playlist, "pl-1"};
  const auto result = router->resolve_stream_in(
      owner, Aspect::Artwork, StreamIntent::OpenStream, CallContext{});
  ASSERT_TRUE(result.ok()) << result.error().message;
  EXPECT_EQ(result.value().origin.library_id, "local-main");
  EXPECT_EQ(result.value().origin.ref, owner);
  EXPECT_FALSE(result.value().origin.aspect.has_value());
  EXPECT_FALSE(result.value().origin.substituted);
  ASSERT_EQ(result.value().origin.chain.size(), 1u);
  EXPECT_TRUE(result.value().origin.chain[0].ok);
  EXPECT_EQ(result.value().origin.chain[0].library_id, "local-main");
}

// 22. 非歌单实体仍走 ArtworkBytes，不能被歌单分支带偏。
TEST(RouterTest, ResolveStreamInNonPlaylistUsesArtworkBytes) {
  Env env;
  const auto local =
      addLibrary(env.registry, "local-main", true, {CapabilityId::ArtworkRead});
  local->artwork_bytes().handler = [](const ArtworkRef &ref,
                                      StreamIntent intent) {
    return artworkStreamFor(ref.owner, intent, "image/jpeg", 9);
  };
  env.build();

  const SourceRef owner{"local-main", EntityType::Album, "al-1"};
  const auto result = env.router->resolve_stream_in(
      owner, Aspect::Artwork, StreamIntent::MetadataOnly, CallContext{});
  ASSERT_TRUE(result.ok()) << result.error().message;
  EXPECT_EQ(result.value().source.entity_type, EntityType::Album);
  ASSERT_EQ(local->artwork_bytes().calls.size(), 1u);
  EXPECT_TRUE(local->playlist_reader().calls.empty());
}

// 23. 取消令牌已置位时，候选循环不得再进入库实现。
TEST(RouterTest, CancelledContextStopsBeforeAttempt) {
  Env env;
  const auto local = addLibrary(env.registry, "local-main");
  env.links->members = {trackRef("local-main", "10")};
  env.links->order = {"local-main"};
  env.build();

  CallContext ctx;
  ctx.cancel = std::make_shared<media_library::RequestCancel>();
  ctx.cancel->cancel(media_library::StopReason::ClientGone);

  const auto result = env.router->resolve_playback(
      trackRef("local-main", "10"), StreamIntent::OpenStream, ctx);
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, ErrorCode::Cancelled);
  EXPECT_TRUE(local->resolver().calls.empty());
}

// 24. 过期 deadline 在检查点惰性转成 Timeout，并同样阻止进入库实现。
TEST(RouterTest, ExpiredDeadlineStopsBeforeAttempt) {
  Env env;
  const auto local = addLibrary(env.registry, "local-main");
  env.links->members = {trackRef("local-main", "10")};
  env.links->order = {"local-main"};
  env.build();

  CallContext ctx;
  ctx.cancel =
      std::make_shared<media_library::RequestCancel>(std::int64_t{0});

  const auto result = env.router->resolve_playback(
      trackRef("local-main", "10"), StreamIntent::OpenStream, ctx);
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, ErrorCode::Timeout);
  EXPECT_TRUE(local->resolver().calls.empty());
}

} // namespace