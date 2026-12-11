#ifndef PLAYLIST_H
#define PLAYLIST_H

#include "core/error.h"
#include "media/domain.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

// 全局歌单存储：每个歌单一个 JSON 文件（<playlist_dir>/<id>.json），不入数据库。
//
// 全局歌单不属于任何媒体库（对外 ref.library_id 为空，序列化为
// `:playlist:<id>`），曲目可以来自不同库。这里直接保存曲目的资源引用与
// 展示快照；封面等派生信息由歌单管理器在组装对外 Playlist 时再解析。
//
// 所有写操作只作用于单个歌单，成功返回更新后的快照；失败时不留部分修改。
namespace playlist {

using media_library::Result;
using media_library::Status;

struct StoredSong {
  media_library::TrackRef ref;
  std::string title;
  std::string artist;
  std::string album;
  std::string album_artist;
  std::optional<std::int64_t> duration_ms;
};

struct StoredPlaylist {
  std::string id; // 32 位十六进制，同时是磁盘文件名
  std::string name;
  std::string description;
  // 封面描述符：序列化的 SourceRef，可为曲目/专辑/艺术家/歌单等。
  // 只持久化 owner，不保存尺寸或图片字节；为空表示没有显式封面。
  std::string artwork_ref;
  std::vector<StoredSong> songs;
};

// 单次原子修改。所有字段都是可选的；空的可选字段表示不改。
struct PlaylistUpdate {
  std::optional<std::string> name;
  std::optional<std::string> description;
  // 非空时整体替换曲目列表（用于 createPlaylist 带 playlistId 的覆盖语义）。
  std::optional<std::vector<StoredSong>> replace_songs;
  std::vector<StoredSong> add_songs;       // 追加到末尾
  std::vector<std::size_t> remove_indices; // 升序且不重复
};

class IPlaylistStore {
public:
  virtual ~IPlaylistStore() = default;

  // 从磁盘重新载入全部歌单。启动时调用一次；重复调用等价于 reload。
  virtual Status load() = 0;

  virtual Result<std::vector<StoredPlaylist>> list() const = 0;
  // 不存在返回 ErrorCode::NotFound。
  virtual Result<StoredPlaylist> get(const std::string &id) const = 0;

  virtual Result<StoredPlaylist> create(const std::string &name,
                                        const std::string &description) = 0;
  virtual Result<StoredPlaylist> rename(const std::string &id,
                                        const std::string &name) = 0;
  virtual Status remove(const std::string &id) = 0;

  // position 为空表示追加到末尾；超出当前长度按末尾处理。
  virtual Result<StoredPlaylist>
  add_songs(const std::string &id, const std::vector<StoredSong> &songs,
            std::optional<std::size_t> position) = 0;

  // indices 按升序解释；任一越界则整次失败，不产生部分修改。
  virtual Result<StoredPlaylist>
  remove_songs(const std::string &id,
               const std::vector<std::size_t> &indices) = 0;

  // from/to 都是当前下标；移动后其余曲目相对顺序不变。
  virtual Result<StoredPlaylist> move_song(const std::string &id,
                                           std::size_t from,
                                           std::size_t to) = 0;
  virtual Result<StoredPlaylist> clear(const std::string &id) = 0;

  // 一次调用完成多字段修改，成功时整体落盘，失败不留部分修改。
  // replace_songs 非空时先整体替换曲目，再按 remove_indices 删除，
  // 最后把 add_songs 追加到末尾。
  virtual Result<StoredPlaylist> update(const std::string &id,
                                        const PlaylistUpdate &change) = 0;
};

// JSON 实现。数据目录来自 config::local.playlist_dir；文件只保存 TrackRef
// 与展示快照，解析时不访问数据库。
std::shared_ptr<IPlaylistStore> make_json_playlist_store();

} // namespace playlist

#endif // PLAYLIST_H
