#include "routing/artwork.h"

#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

namespace media_library {
namespace {

class ArtworkServiceImpl final : public ArtworkService {
public:
  ArtworkServiceImpl(std::shared_ptr<MediaRouter> router,
                     std::shared_ptr<LibraryRegistry> registry,
                     ArtworkServiceOptions options)
      : router_(std::move(router)), registry_(std::move(registry)),
        options_(options) {
    if (router_ == nullptr) {
      throw std::invalid_argument("make_artwork_service: router is null");
    }
    if (registry_ == nullptr) {
      throw std::invalid_argument("make_artwork_service: registry is null");
    }
  }

  Result<OpenedArtwork> open(const ArtworkRef &ref, const CallContext &ctx,
                             bool want_stream) override {
    const StreamIntent intent =
        want_stream ? StreamIntent::OpenStream : StreamIntent::MetadataOnly;
    // 歌单封面是单源：只在歌单自己的库里找，不跨库回退、不换源。
    // 其他实体保持多源封面路径不变。
    Result<Sourced<ResolvedStream>> routed =
        ref.owner.entity_type == EntityType::Playlist
            ? router_->resolve_stream_in(ref.owner, Aspect::Artwork, intent, ctx)
            : router_->resolve_artwork_source(ref, intent, ctx);
    if (!routed.ok()) {
      return Result<OpenedArtwork>::failure(routed.error());
    }

    Sourced<ResolvedStream> sourced = std::move(routed).value();
    if (want_stream && sourced.value.stream == nullptr) {
      return Result<OpenedArtwork>::failure(Error::make(
          ErrorCode::Internal, "artwork stream is not available"));
    }

    OpenedArtwork out;
    out.info.etag = sourced.value.metadata.etag.value_or(std::string{});
    out.info.library_id = std::move(sourced.origin.library_id);
    out.resolved = std::move(sourced.value);
    return Result<OpenedArtwork>::success(std::move(out));
  }

private:
  std::shared_ptr<MediaRouter> router_;
  std::shared_ptr<LibraryRegistry> registry_;
  ArtworkServiceOptions options_;
};

} // namespace

std::shared_ptr<ArtworkService>
make_artwork_service(std::shared_ptr<MediaRouter> router,
                     std::shared_ptr<LibraryRegistry> registry,
                     const ArtworkServiceOptions &options) {
  return std::make_shared<ArtworkServiceImpl>(std::move(router),
                                              std::move(registry), options);
}

} // namespace media_library
