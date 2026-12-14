// Router / MediaRouter 批量曲目读取测试。
//
// 只覆盖 Batch 路径：按 library_id 分组、每组一次 CatalogReader::get_tracks、
// 按输入顺序合并、组级失败只影响该组、取消返回外层错误，以及 MediaRouter
// 为每项补 origin。用最小 fake，不读配置、不连数据库、不访问网络。

#include "core/error.h"
#include "core/request_cancel.h"
#include "media/domain.h"
#include "media/library.h"
#include "media/registry.h"
#include "routing/media_router.h"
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
using media_library::Library;
using media_library::LibraryIdentity;
using media_library::LibraryRegistration;
using media_library::LibraryRegistry;
using media_library::LinkOverrides;
using media_library::LinkedRef;
using media_library::make_library_registry;
using media_library::make_media_router;
using media_library::make_memory_aggregate_priority;
using media_library::make_router;
using media_library::Page;
using media_library::PageRequest;
using media_library::Result;
using media_library::Router;
using media_library::SourceRef;
using media_library::Status;
using media_library::Track;
using media_library::TrackBatchItem;
using media_library::TrackRef;

class FakeCatalogReader final : public CatalogReader {
public:
  using Handler =
      std::function<Result<std::vector<TrackBatchItem>>(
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

  void initialize() {
    register_capability<CatalogReader>(reader_);
  }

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
  Result<EntityLinkView> find_link(const SourceRef &,
                                   const CallContext &) const override {
    return Result<EntityLinkView>::failure(
        Error::make(ErrorCode::NotFound, "no link"));
  }
  Result<std::vector<LinkedRef>> refs_of(const SourceRef &,
                                         const CallContext &) const override {
    return Result<std::vector<LinkedRef>>::success({});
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

Track makeTrack(const TrackRef &ref) {
  Track track;
  track.ref = ref;
  track.title = ref.library_id + ":" + ref.entity_id;
  return track;
}

TrackBatchItem successItem(const TrackRef &ref) {
  return TrackBatchItem::success(makeTrack(ref));
}

std::shared_ptr<BatchLibrary>
addLibrary(const std::shared_ptr<LibraryRegistry> &registry,
           const std::string &id) {
  auto library = std::make_shared<BatchLibrary>(id);
  library->initialize();
  LibraryRegistration registration;
  registration.library_id = id;
  registration.display_name = id;
  EXPECT_TRUE(registry->add(library, registration).ok()) << "register " << id;
  return library;
}

struct Env {
  std::shared_ptr<LibraryRegistry> registry = make_library_registry();
  std::shared_ptr<Router> router;

  void build() {
    router = make_router(registry, std::make_shared<NullLinks>(),
                         std::make_shared<NullAspectPriority>(),
                         make_memory_aggregate_priority());
  }
};

TEST(TrackBatchRouterTest, GroupsByLibraryAndPreservesInputOrder) {
  Env env;
  auto a = addLibrary(env.registry, "a");
  auto b = addLibrary(env.registry, "b");
  env.build();

  a->reader().handler = [](const std::vector<TrackRef> &refs) {
    std::vector<TrackBatchItem> out;
    for (const TrackRef &ref : refs) {
      out.push_back(successItem(ref));
    }
    return Result<std::vector<TrackBatchItem>>::success(std::move(out));
  };
  b->reader().handler = a->reader().handler;

  const std::vector<TrackRef> refs = {
      trackRef("a", "1"), trackRef("b", "1"), trackRef("a", "2"),
      trackRef("b", "2"), trackRef("a", "3")};
  const auto result = env.router->get_tracks(refs, CallContext{});

  ASSERT_TRUE(result.ok()) << result.error().message;
  ASSERT_EQ(result.value().size(), refs.size());
  for (std::size_t i = 0; i < refs.size(); ++i) {
    ASSERT_TRUE(result.value()[i].ok()) << i;
    EXPECT_EQ(result.value()[i].value().ref, refs[i]);
  }
  ASSERT_EQ(a->reader().calls.size(), 1u);
  ASSERT_EQ(b->reader().calls.size(), 1u);
  EXPECT_EQ(a->reader().calls[0],
            (std::vector<TrackRef>{refs[0], refs[2], refs[4]}));
  EXPECT_EQ(b->reader().calls[0],
            (std::vector<TrackRef>{refs[1], refs[3]}));
}

TEST(TrackBatchRouterTest, GroupFailureOnlyMarksThatGroup) {
  Env env;
  auto a = addLibrary(env.registry, "a");
  auto b = addLibrary(env.registry, "b");
  env.build();

  a->reader().handler = [](const std::vector<TrackRef> &) {
    return Result<std::vector<TrackBatchItem>>::failure(
        Error::make(ErrorCode::ProviderUnavailable, "a is down"));
  };
  b->reader().handler = [](const std::vector<TrackRef> &refs) {
    std::vector<TrackBatchItem> out;
    for (const TrackRef &ref : refs) {
      out.push_back(successItem(ref));
    }
    return Result<std::vector<TrackBatchItem>>::success(std::move(out));
  };

  const std::vector<TrackRef> refs = {trackRef("a", "1"),
                                      trackRef("b", "1"),
                                      trackRef("a", "2")};
  const auto result = env.router->get_tracks(refs, CallContext{});

  ASSERT_TRUE(result.ok()) << result.error().message;
  ASSERT_EQ(result.value().size(), 3u);
  EXPECT_FALSE(result.value()[0].ok());
  EXPECT_EQ(result.value()[0].error().code, ErrorCode::ProviderUnavailable);
  EXPECT_TRUE(result.value()[1].ok());
  EXPECT_EQ(result.value()[1].value().ref, refs[1]);
  EXPECT_FALSE(result.value()[2].ok());
  EXPECT_EQ(result.value()[2].error().code, ErrorCode::ProviderUnavailable);
}

TEST(TrackBatchRouterTest, EmptyInputDoesNotCallAnyReader) {
  Env env;
  auto a = addLibrary(env.registry, "a");
  env.build();

  const auto result = env.router->get_tracks({}, CallContext{});

  ASSERT_TRUE(result.ok());
  EXPECT_TRUE(result.value().empty());
  EXPECT_TRUE(a->reader().calls.empty());
}

TEST(TrackBatchRouterTest, CancelledContextFailsOuterResult) {
  Env env;
  auto a = addLibrary(env.registry, "a");
  env.build();

  auto cancel = std::make_shared<musicd::RequestCancel>();
  cancel->cancel(musicd::StopReason::ClientGone);
  CallContext ctx;
  ctx.cancel = cancel;

  const auto result = env.router->get_tracks({trackRef("a", "1")}, ctx);

  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, ErrorCode::Cancelled);
  EXPECT_TRUE(a->reader().calls.empty());
}

TEST(TrackBatchRouterTest, MediaRouterAddsOriginAndKeepsItemFailures) {
  Env env;
  auto a = addLibrary(env.registry, "a");
  env.build();
  auto media = make_media_router(env.router);

  a->reader().handler = [](const std::vector<TrackRef> &refs) {
    std::vector<TrackBatchItem> out;
    out.push_back(successItem(refs[0]));
    out.push_back(TrackBatchItem::failure(
        Error::make(ErrorCode::NotFound, "track missing")));
    return Result<std::vector<TrackBatchItem>>::success(std::move(out));
  };

  const std::vector<TrackRef> refs = {trackRef("a", "1"), trackRef("a", "2")};
  const auto result = media->get_tracks(refs, CallContext{});

  ASSERT_TRUE(result.ok()) << result.error().message;
  ASSERT_EQ(result.value().size(), 2u);
  ASSERT_TRUE(result.value()[0].ok());
  EXPECT_EQ(result.value()[0].value().value.ref, refs[0]);
  EXPECT_EQ(result.value()[0].value().origin.library_id, "a");
  EXPECT_EQ(result.value()[0].value().origin.ref, refs[0]);
  ASSERT_FALSE(result.value()[1].ok());
  EXPECT_EQ(result.value()[1].error().code, ErrorCode::NotFound);
}

} // namespace
