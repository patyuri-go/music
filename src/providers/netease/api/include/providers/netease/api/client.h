#ifndef API_API_ENHANCED_CLIENT_H
#define API_API_ENHANCED_CLIENT_H

#include "providers/netease/api/transport.h"
#include "core/error.h"
#include "media/library.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace config {
class INeteaseConfig;
} // namespace config

namespace api_enhanced {

struct NeteaseClientOptions {
  // 明文凭据：随每次请求透传，绝不写日志、错误或响应。
  std::string cookie;
  // 非空时每次白名单请求从这里读最新 cookie；cookie 字段仅作为测试/live
  // 场景的 fallback。
  std::shared_ptr<config::INeteaseConfig> netease_config;
  // 可选：透传 realIP。
  std::string real_ip;
  std::string default_level{"exhigh"};
  // 仅保留字段以免破坏配置/构造调用；客户端内部 JSON 缓存已移除，
  // 领域元数据缓存由 cache::IMetadataCache 负责。
  int metadata_ttl_ms{600000};
  int cache_capacity{512};
};

struct NeteaseLoginStatus {
  bool authenticated{false};
  std::optional<std::int64_t> user_id;
  std::string nickname;
  // VIP 类型：0 普通、11 音乐包、10 畅听包等。仅用于诊断。
  int vip_type{0};
};

// ---------------------------------------------------------------------------
// 轻量 DTO：只保留领域映射需要的字段，避免 media_library 依赖具体 JSON 库。
// 这些结构是「平台响应」的形状，不是领域对象。
// ---------------------------------------------------------------------------

struct NeteaseArtistRef {
  std::int64_t id{0};
  std::string name;
};

struct NeteaseAlbumBrief {
  std::int64_t id{0};
  std::string name;
  std::string pic_url;
  // 合集歌手：优先 artists[]，为空时回退 artist 单对象。
  std::vector<NeteaseArtistRef> artists;
  std::int64_t publish_time_ms{0};
  std::vector<std::string> tags;
  std::string description;
};

// 可选音质清单里的一档（l/m/h/sq/hr），不是实际播放音质。
struct NeteaseQuality {
  bool present{false};
  std::int64_t br{0};
  std::int64_t size{0};
  std::int64_t sample_rate{0};
};

struct NeteaseSong {
  std::int64_t id{0};
  std::string name;
  std::int64_t duration_ms{0};
  // 0 免费、1 VIP、4 需购买专辑、8 非会员低音质。
  int fee{0};
  // no == 0 表示缺省。
  int no{0};
  // cd 可能是字符串（"1"），也可能是数字；0 表示缺省。
  int cd{0};
  std::int64_t publish_time_ms{0};
  // alia：备注（原曲出处、影视剧名等），可能一条里用 `|` 分段。
  std::vector<std::string> alias;
  // tns：译名。
  std::vector<std::string> translated_names;
  std::vector<NeteaseArtistRef> artists;
  // al{} 只给 id/name/picUrl，没有艺术家。
  NeteaseAlbumBrief album;
  NeteaseQuality l;
  NeteaseQuality m;
  NeteaseQuality h;
  NeteaseQuality sq;
  NeteaseQuality hr;
};

struct NeteaseAlbum {
  NeteaseAlbumBrief brief;
  std::vector<NeteaseSong> songs;
};

struct NeteaseArtist {
  std::int64_t id{0};
  std::string name;
  std::string pic_url;
  std::int64_t album_size{0};
  std::int64_t music_size{0};
  std::string brief_desc;
};

struct NeteaseSongUrl {
  std::string url;
  // "mp3" | "flac" | 其它平台格式。
  std::string type;
  std::int64_t bitrate{0};
  std::int64_t size{0};
  std::int64_t sample_rate{0};
  std::string level_name;
  // 直链有效期，单位秒。
  std::int64_t expi_seconds{0};
  int fee{0};
  int code{0};
  // freeTrialInfo 非空 ⇒ 这是试听片段。
  bool free_trial{false};
  std::int64_t trial_end_seconds{0};
  // 平台给出的歌曲真实时长（试听片段时也是完整时长）。
  std::int64_t time_ms{0};
};

// /lyric/new 的原始文本。解析成领域模型是媒体库层的事（见
// media_library/lyric_parser.h）：客户端只负责把平台的三条轨取出来。
//   body         正文轨：YRC（逐字）或 LRC
//   translation  译文轨（tlyric / ytlrc，LRC）
//   romanization 注音轨（romalrc，LRC）
struct NeteaseLyrics {
  std::string body;
  std::string translation;
  std::string romanization;
  // pureMusic：平台用「纯音乐，请欣赏」占位，那不是歌词。
  bool pure_music{false};
};

// 歌单。/playlist/detail 与 /user/playlist 的条目形状基本一致。
struct NeteasePlaylist {
  std::int64_t id{0};
  std::string name;
  std::string cover_img_url;
  std::int64_t track_count{0};
  std::int64_t update_time_ms{0};
  // creator.userId / creator.nickname；只取展示需要的两个字段。
  std::string creator_name;
  std::string description;
  std::vector<std::string> tags;
};

template <typename T> struct NeteasePage {
  std::vector<T> items;
  bool has_more{false};
};

// api-enhanced 的 JSON 客户端。
// 职责边界：负责拼 query（cookie / realIP / limit 等）、解析 JSON、
// 把「平台限制」翻译成 RestrictionCode；传输故障由 transport 负责。
class NeteaseClient {
public:
  NeteaseClient(std::shared_ptr<NeteaseTransport> transport,
                NeteaseClientOptions options);

  // 健康探测：/login/status 的 account 非空即已登录。
  // 注意该端点的响应体是 {"data":{...}}，account 在 data 下。
  media_library::Result<NeteaseLoginStatus>
  login_status(const media_library::CallContext &ctx);

  // /song/detail?ids=：一次最多 500 个。返回顺序由平台决定。
  media_library::Result<std::vector<NeteaseSong>>
  song_detail(const std::vector<std::int64_t> &ids,
              const media_library::CallContext &ctx);

  // /album?id=：顶层 songs[] 才是曲目（album.songs 可能为空）。
  media_library::Result<NeteaseAlbum>
  album(std::int64_t id, const media_library::CallContext &ctx);

  // /artists?id=
  media_library::Result<NeteaseArtist>
  artist(std::int64_t id, const media_library::CallContext &ctx);

  // /artist/album?id=&limit=&offset= → hotAlbums[] + more
  media_library::Result<NeteasePage<NeteaseAlbumBrief>>
  artist_albums(std::int64_t id, int limit, int offset,
                const media_library::CallContext &ctx);

  // /cloudsearch?type=1
  media_library::Result<NeteasePage<NeteaseSong>>
  search_songs(const std::string &keywords, int limit, int offset,
               const media_library::CallContext &ctx);

  // /cloudsearch?type=10
  media_library::Result<NeteasePage<NeteaseAlbumBrief>>
  search_albums(const std::string &keywords, int limit, int offset,
                const media_library::CallContext &ctx);

  // /cloudsearch?type=100
  media_library::Result<NeteasePage<NeteaseArtist>>
  search_artists(const std::string &keywords, int limit, int offset,
                 const media_library::CallContext &ctx);

  // /song/url/v1?id=&level=：直链短时有效，永不缓存。
  media_library::Result<NeteaseSongUrl>
  song_url(std::int64_t id, const std::string &level,
           const media_library::CallContext &ctx);

  // /lyric/new?id=：只取 lrc / tlyric / romalrc / yrc 四路原始文本，
  // 解析成领域模型由媒体库层负责（media_library/lyric_parser.h）。
  // 无歌词时 body 为空（由媒体库层翻译成 NotFound）。
  media_library::Result<NeteaseLyrics>
  lyric(std::int64_t id, const media_library::CallContext &ctx);

  // /user/playlist?uid=&limit=&offset=：用户「我的歌单」。
  // uid 为空由调用方拦下（媒体库层返回 InvalidRequest）。
  media_library::Result<NeteasePage<NeteasePlaylist>>
  user_playlists(const std::string &uid, int limit, int offset,
                 const media_library::CallContext &ctx);

  // /playlist/detail?id=
  //
  // cacheable 参数保留仅为兼容旧调用点；客户端不再有 JSON 缓存。
  media_library::Result<NeteasePlaylist>
  playlist(std::int64_t id, const media_library::CallContext &ctx,
           bool cacheable = true);

  // /playlist/track/all?id=&limit=&offset=：只返回曲目，不含歌单元信息。
  media_library::Result<NeteasePage<NeteaseSong>>
  playlist_tracks(std::int64_t id, int limit, int offset,
                  const media_library::CallContext &ctx);

  // 写歌单。调用方负责先确认 cookie 存在；这些端点仍在统一 cookie 白名单内。
  media_library::Result<std::int64_t>
  create_playlist(const std::string &name,
                  const media_library::CallContext &ctx);
  media_library::Status delete_playlist(std::int64_t id,
                                        const media_library::CallContext &ctx);
  media_library::Status rename_playlist(std::int64_t id,
                                        const std::string &name,
                                        const media_library::CallContext &ctx);
  media_library::Status
  update_playlist_description(std::int64_t id, const std::string &description,
                              const media_library::CallContext &ctx);
  media_library::Status
  add_playlist_tracks(std::int64_t id,
                      const std::vector<std::int64_t> &track_ids,
                      const media_library::CallContext &ctx);
  media_library::Status
  remove_playlist_tracks(std::int64_t id,
                         const std::vector<std::int64_t> &track_ids,
                         const media_library::CallContext &ctx);

  // 当前是否配置了 cookie。每次读取配置接口的最新值，失败时回退到构造参数。
  bool has_cookie() const;

  const NeteaseClientOptions &options() const noexcept { return options_; }

private:
  // GET 并解析；cacheable 参数仅为旧调用点保留，当前实现始终直达 transport。
  media_library::Result<std::string>
  get_json(const std::string &path,
           std::vector<std::pair<std::string, std::string>> query,
           const media_library::CallContext &ctx, bool cacheable = true);

  std::string current_cookie() const;

  std::shared_ptr<NeteaseTransport> transport_;
  NeteaseClientOptions options_;
};

} // namespace api_enhanced

#endif // API_API_ENHANCED_CLIENT_H
