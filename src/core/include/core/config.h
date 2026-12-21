#ifndef CONFIG_H
#define CONFIG_H

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace config {
namespace fs = std::filesystem;

// 数字优先级的合法上限；0 合法，越小越优先。
constexpr std::int32_t kMaxLibraryPriority = 1000000;

// 配置与插件允许的 aspect 集合；未知 aspect 一律拒绝。
inline bool known_library_aspect(std::string_view aspect) noexcept {
  return aspect == "metadata" || aspect == "lyrics" || aspect == "stream" ||
         aspect == "artwork" || aspect == "search";
}

struct ImageCacheConfig {
  bool enabled{true};
  fs::path dir{"./img_tmp"};
  std::uintmax_t max_bytes{2ull * 1024 * 1024 * 1024};
  // 再验证间隔（毫秒）。命中缓存且距上次验证超过该值时入队再验证；
  // 0 表示每次命中都入队。与过期淘汰无关：GC 不再按时间删除文件。
  std::int64_t revalidate_interval_ms{604800000};
  // 后台再验证线程数；0 表示关闭后台再验证（命中不再入队）。
  int revalidate_workers{2};
  // 再验证队列容量；0 表示不限制（按 key 去重，规模受缓存条目数约束）。
  std::int64_t revalidate_queue_capacity{256};
  int gc_interval_seconds{3600};
};

// 本地媒体库：全局只允许一个，id 可配（默认 local-main）。
// 音频与封面二进制统一由外部存储服务按实体 id 提供。
struct LocalLibraryConfig {
  std::string id{"local-main"};
  fs::path playlist_dir{"./playlists"};
  // 领域元数据缓存 TTL（毫秒）；<=0 关闭本地库的元数据缓存。
  int metadata_ttl_ms{600000};
  // 媒体库工厂使用的有效配置块 JSON（已合并环境变量/命令行覆盖）。
  std::string options_json;

  // 存储服务地址。host 只能是主机名/IP，不带 scheme、端口、路径。
  std::string storage_host{"127.0.0.1"};
  int storage_port{5666};
  std::string storage_scheme{"http"};
  int storage_timeout_ms{5000};
};

// 网易云音乐（经 api-enhanced 适配）。
// cookie 是明文凭据：只在这里与请求头发送路径上存在，绝不进日志/错误/响应。
// id 目前必须是 netease-main：实体引用由 api-enhanced 的常量生成。
struct NeteaseConfig {
  std::string id{"netease-main"};
  bool enabled{false};
  std::string api_base{"http://127.0.0.1:3000"};
  std::string cookie;
  // standard | higher | exhigh | lossless | hires
  std::string default_level{"exhigh"};
  // 网易云用户 id，用于列出「我的歌单」；留空则 list_playlists 返回 InvalidRequest。
  std::string uid;
  int timeout_ms{8000};
  // 领域元数据缓存 TTL（毫秒）；<=0 关闭该库的元数据缓存。
  int metadata_ttl_ms{600000};
  // 媒体库工厂使用的有效配置块 JSON（已合并环境变量/命令行覆盖）。
  std::string options_json;
  // 同时在飞的 HTTP 请求数上限。注意它同时被两层使用：
  //   * 库级准入（注册表按库操作计数）；
  //   * 传输层闸门（按真实 HTTP 请求计数）。
  int max_concurrency{4};
  // 同一库任意两次 HTTP 请求「发起时刻」的最小间隔；0 表示不限。
  // 只作用于真实请求：领域元数据缓存命中不会占间隔。
  int min_request_interval_ms{0};
  // 可选：透传 realIP，规避地域风控。
  std::string real_ip;
};

// Subsonic / Navidrome 兼容门面（供第三方客户端使用）。
// 独立端口运行，与 Jellyfin 门面平行；不做账号校验。
struct SubsonicConfig {
  bool enabled{false};
  int port{4533};
  std::string server_name{"musicd"};
  int default_page_size{50};
  // 每请求一行访问日志；凭据类参数（u/t/s/p）永不打印。
  bool log_requests{true};
  // CORS 允许的来源：`*` 回显任意 Origin、`a,b` 白名单、空串关闭。
  // 浏览器里的 Web 客户端是跨源访问，缺这个头会表现成 "Failed to fetch"。
  std::string cors_allow_origin{"*"};
};

// 每个方面一套数字优先级：aspect -> library_id -> int32。
// aspect 仅允许 metadata / lyrics / stream / artwork / search。
// 数字越小越优先，允许相同；未出现表示“无数字”，不表示 0。
using LibraryPriorityMap =
    std::map<std::string, std::map<std::string, std::int32_t>>;

// 单个媒体库的配置。type 决定 options 的活动成员：
// "local" -> LocalLibraryConfig，"netease" -> NeteaseConfig。
// id 在整份配置内唯一；enabled=false 表示保留配置但不参与运行。
struct LibraryConfig {
  std::string type;
  std::string id;
  // 必填非空；用于界面与日志展示。
  std::string display_name;
  bool enabled{true};
  std::variant<LocalLibraryConfig, NeteaseConfig> options;
};

using LibrariesConfig = std::vector<LibraryConfig>;

// 本地 SQLite 主库。


// 远端主库：直接连外部提供的 PostgreSQL 服务（SOCI + 系统 libpq）。
//
// `url` 是 libpq 连接串，两种写法都接受：
//   1. URI：`postgresql://[user[:pass]@]host[:port][/dbname][?k=v...]`
//   2. 关键字：`host=127.0.0.1 port=5432 user=musicd`
// `password` / `dbname` 会追加到 `url` 上（URI 走查询参数，关键字形式直接追加）。
// `url` 为空表示不启用 PostgreSQL，主库回退到 `sql`。
struct DatabasePostgresConfig {
  std::string url;
  std::string user{"musicd"};
  std::string password;
  std::string dbname{"music"};
  // password 为空时回退读取该环境变量；两者都空则由服务端认证失败报错。
  std::string password_env{"MUSICD_DB_PASSWORD"};
  // 追加到连接串的 sslmode；空表示不追加。取值见 libpq 文档。
  std::string sslmode;
  int connect_timeout_seconds{5};
};

// 字节出口的线程池与超时。
//
// 音频与封面各自的阻塞任务池：打开上游、探总长、逐块读都在这里做，
// 避免以前「每请求 detach 一个线程」把线程数和内存撑爆。
// 队列满时同步回 503 + Retry-After，让客户端稍后重试。
struct HttpStreamConfig {
  // 音频池：同时读上游音频流的线程数。
  int audio_workers{4};
  // 音频等待队列。满了直接 503。
  int audio_queue{100};
  // 图片池：封面可能是远端大图，单独隔离，避免拖慢音频。
  int image_workers{2};
  int image_queue{100};
  // 单次等待上限：等 Drogon 交回 ResponseStream，以及等慢客户端腾出
  // 发送缓冲。超时即中止上游并断连。
  int send_timeout_ms{30000};
  // 开流阶段的预算（从流式入口算起，含排队、打开上游、探测响应头）。
  // 响应一旦提交就清除，不限制长音频本身。0 表示不设预算。
  int setup_timeout_ms{30000};
  // 上游生产者与消费者之间的字节水位。写满就阻塞 curl，把背压传回上游。
  // 这是「不把整个文件读进内存」的唯一保障。
  int upstream_buffer_bytes{1024 * 1024};
};

// 会阻塞的 HTTP API handler 专用池（搜索、歌单、详情、歌词等）。
//
// 与音频/封面池隔离：慢的元数据查询不挤占字节流线程，反之亦然。
// 队列满时立即 503；排队或执行超过请求预算时回 504。
struct HttpApiPoolConfig {
  // 整个请求的预算（从 HTTP 入口开始算，含排队）。0 表示不设预算。
  int request_timeout_ms{30000};
  int request_workers{8};
  int request_queue{256};
};

// 插件 action 专用池。与 http_api_pool 隔离：插件 handler 只在插件自己的
// runner 线程执行 Lua，池只负责调度宿主侧的等待与超时。
// 队列满时立即 503；排队或执行超过统一预算时回 504。
struct PluginApiPoolConfig {
  int workers{4};
  int queue{64};
  // 从 HTTP 入口算起的统一预算（含排队）。0 表示不设预算。
  int timeout_ms{30000};
};

// 歌单领域模型缓存的运行参数。作为 Config 的一节，由配置存储统一持有；
// 校验规则见 IPlaylistConfig::apply。
struct PlaylistCacheConfig {
  // 歌单成员列表的新鲜度；超过后先返回旧值，再由后台验证任务刷新。
  std::chrono::milliseconds playlist_ttl{3000};
  // 单曲领域模型的新鲜度；与歌单成员分别计时，互不牵连。
  std::chrono::milliseconds track_ttl{3000};
  // 后台验证线程数，至少为 1。
  std::size_t workers{2};
  // 后台验证队列容量，至少为 1；满时丢弃新任务，由下一次请求重投。
  std::size_t queue_capacity{1024};
};

// 主库配置。主库只支持 PostgreSQL；SQLite 仅用于本地缓存库
// （见 db::openSqliteSession）。
struct DatabaseConfig {
  DatabasePostgresConfig postgres;
};

struct Config {
  DatabaseConfig database;
  fs::path static_dir{"web"};
  // 插件根目录。相对路径相对于配置文件所在目录；空值表示禁用插件。
  fs::path plugins_dir{"plugins"};
  // true 时任一插件加载失败都终止启动；false 时只记录错误。
  bool strict_plugins{false};
  // 主服务端口（配置文件键名 main_port）。
  int port{5667};
  int page_size{50};
  bool transcode_enabled{false};
  bool jellyfin_enabled{true};
  int jellyfin_port{9000};
  std::string jellyfin_server_name{"musicd"};
  SubsonicConfig subsonic;
  ImageCacheConfig image_cache;
  HttpStreamConfig http_stream;
  HttpApiPoolConfig http_api_pool;
  PluginApiPoolConfig plugin_api_pool;
  // 媒体库配置的唯一权威来源。
  LibrariesConfig libraries;
  PlaylistCacheConfig playlist_cache;
  // 每个方面的数字优先级；未配置的方面走统一兜底顺序。
  LibraryPriorityMap library_priority;
};

const Config &get();
const Config &load(const std::string &file = "config.json");

// 将 plugins_dir 解析为绝对路径。空值保持为空（禁用插件）；相对路径
// 优先相对于配置文件所在目录，配置文件不存在时相对于当前工作目录。
fs::path resolve_plugins_dir(const std::string &config_file,
                             const fs::path &plugins_dir);

// 生成工厂使用的有效配置块 JSON。调用前应先同步 options.id / options.enabled。
std::string library_options_json(const LibraryConfig &library);

// 命令行覆盖：在 load() 之后调用，修改已加载的配置。
void setPort(int port);
void setJellyfinPort(int port);
void setJellyfinEnabled(bool enabled);

} // namespace config

#endif
