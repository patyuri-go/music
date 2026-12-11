#ifndef PLAYLIST_STORE_H
#define PLAYLIST_STORE_H

#include "media/domain.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// 全局歌单存储的内部契约（PlaylistDirectory 专用）。
//
// 全局歌单不属于任何媒体库：ref.library_id 为空，曲目可以来自不同库。
// 这里直接保存曲目的资源引用与展示快照；封面等派生信息由管理器在组装
// 对外 Playlist 时再解析，存储层不感知路由器，也不做跨库事务。
//
// 所有写操作只作用于单个歌单，成功返回更新后的快照；失败时不得留下
// 部分修改。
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
  std::string id;
  std::string name;
  std::string description;
  std::vector<StoredSong> songs;
};

class IPlaylistStore {
public:
  virtual ~IPlaylistStore() = default;

  // 从持久化介质读入内存。启动时调用一次；重复调用应重新加载。
  virtual Status load() = 0;

  virtual Result<std::vector<StoredPlaylist>> list() const = 0;
  virtual Result<StoredPlaylist> get(const std::string &id) const = 0;

  virtual Result<StoredPlaylist> create(const std::string &name,
                                        const std::string &description) = 0;
  virtual Result<StoredPlaylist> rename(const std::string &id,
                                        const std::string &name) = 0;
  virtual Status remove(const std::string &id) = 0;

  // position 为空表示追加到末尾。
  virtual Result<StoredPlaylist>
  add_tracks(const std::string &id,
             const std::vector<media_library::TrackRef> &tracks,
             std::optional<std::size_t> position) = 0;
  virtual Result<StoredPlaylist>
  remove_tracks(const std::string &id,
                const std::vector<std::size_t> &indices) = 0;
  virtual Result<StoredPlaylist> move_track(const std::string &id,
                                            std::size_t from,
                                            std::size_t to) = 0;
  virtual Result<StoredPlaylist> clear(const std::string &id) = 0;
};

} // namespace playlist

#endif // PLAYLIST_STORE_H