#ifndef MEDIA_LIBRARY_MEDIA_RUNTIME_H
#define MEDIA_LIBRARY_MEDIA_RUNTIME_H

#include "routing/artwork.h"
#include "cache/cache_library.h"
#include "core/config.h"
#include "routing/entity_link.h"
#include "media/library.h"
#include "routing/media_router.h"
#include "routing/playlist_directory.h"
#include "media/registry.h"
#include "media/snapshot.h"
#include "storage/storage_reader.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace config {
class INeteaseConfig;
}

namespace media_library {

// 一个待创建的库。组合根的注册路径只认这个结构，不认识具体库类型。
//
// options_json 是该库配置块经环境变量/命令行覆盖后的有效 JSON 文本；
// 工厂自己解析成各自的 Options，注册表不解释里面的平台字段。
struct LibrarySpec {
  std::string library_id;
  std::string display_name;
  PlatformKind platform = PlatformKind::Local;
  std::string options_json;
  // 同方面的内建顺序（本地优先，其次这里）；AspectPriority 的显式顺序优先。
  int priority = 0;
};

// 按配置创建库实例。失败必须让启动失败，不能静默少一个库。
using LibraryFactory =
    std::function<Result<std::shared_ptr<Library>>(const LibrarySpec &)>;

// 单个方面的媒体库顺序。aspect：metadata / lyrics / stream / artwork / search。
// metadata/lyrics/stream/artwork 走实体链接解析；search 走多库聚合分层。
struct PriorityOrder {
  std::string aspect;
  std::vector<std::string> library_ids;
};

// 一个待注册的库：顺序即注册顺序（AspectPriority 的内建顺序仍由 platform/priority 决定）。
struct LibrarySetup {
  LibrarySpec spec;
  // 外部已经构造好的库（如 Lua 插件自注册）。非空时跳过工厂，直接注册。
  std::shared_ptr<Library> instance;
  bool enabled = true;
  LibraryLimits limits;
  // 注册时的初始健康状态（未登录的网易云直接标 Unauthenticated）。
  HealthState initial_health = HealthState::Ok;
  // 初始健康的原因（如未登录 = AuthRequired）。
  std::optional<ErrorCode> initial_health_reason;
};

// 整个运行期的装配参数：配置里的库清单 + 方面优先级 + 共享缓存。
struct MediaRuntimeOptions {
  std::vector<LibrarySetup> libraries;
  std::vector<PriorityOrder> orders;
  CacheLibraryOptions cache;
  // 本地库的字节来源。为空时本地库只提供元数据，真正取字节返回
  // ProviderUnavailable。
  std::shared_ptr<storage::IStorageReader> storage;
  // 网易云运行期配置接口。为空时客户端退回 options_json 里的 cookie，
  // 方便测试和离线路由。
  std::shared_ptr<config::INeteaseConfig> netease_config;
};

// 把配置层的媒体库清单与方面优先级转换为运行期装配参数。
//
// 只做纯转换，不创建库、不改注册表。libraries 必须已通过配置层校验：
// 恰好一个 local、display_name 非空、启用 netease 只能是 netease-main。
// 失败返回 InvalidRequest，调用方不得继续启动。
Result<MediaRuntimeOptions> build_media_runtime_options(
    const config::LibrariesConfig &libraries,
    const std::vector<config::LibraryPriorityConfig> &priority,
    const CacheLibraryOptions &cache);

// 组合根的生命周期：构造即建注册表、按配置调用工厂、创建缓存并组装路由；
// 析构按注册逆序关闭所有库后关闭缓存。进程内只允许一个实例（Jellyfin 门面
// 与主服务共用同一套媒体库）。构造失败抛异常，启动方不得继续运行。
struct RuntimeState;

class MediaRuntime {
public:
  explicit MediaRuntime(const MediaRuntimeOptions &options);
  ~MediaRuntime();

  MediaRuntime(const MediaRuntime &) = delete;
  MediaRuntime &operator=(const MediaRuntime &) = delete;

private:
  std::shared_ptr<RuntimeState> state_;
};

bool media_runtime_initialized() noexcept;

// 共享图片缓存库；未初始化或缓存初始化失败时为空。
std::shared_ptr<CacheLibrary> cache_library_ptr() noexcept;

// 返回空表示运行期尚未初始化。HTTP 层用这个判断，避免异常穿过请求处理。
std::shared_ptr<MediaRouter> media_router_ptr() noexcept;
// 播放列表总管：与 MediaRouter 并列的另一条入口（歌单走它，不走路由器）。
std::shared_ptr<IPlaylistDirectory> playlist_directory_ptr() noexcept;
std::shared_ptr<LibraryRegistry> library_registry_ptr() noexcept;
std::shared_ptr<EntityLinkResolver> entity_links_ptr() noexcept;
std::shared_ptr<ArtworkService> artwork_service_ptr() noexcept;

// 未初始化属于程序错误。
MediaRouter &media_router();
IPlaylistDirectory &playlist_directory();
LibraryRegistry &library_registry();
EntityLinkResolver &entity_links();
ArtworkService &artwork_service();

// —— 过渡期兼容访问器（TODO(N6): 旧 /api 的 int id 路由下线后删除）
//
// 旧 /api 的部分路由仍以「库内部 int id」寻址（如 /api/track/<int>/file），
// 需要在组合根内部 dynamic_cast 到本地库做 id 翻译；找不到则返回空。
std::optional<SourceRef> compat_ref_for(EntityType type, int internal_id);

} // namespace media_library

#endif // MEDIA_LIBRARY_MEDIA_RUNTIME_H
