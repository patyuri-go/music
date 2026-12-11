#ifndef MEDIA_LIBRARY_PLAYLIST_DIRECTORY_H
#define MEDIA_LIBRARY_PLAYLIST_DIRECTORY_H

#include "media/domain.h"
#include "media/library.h"
#include "routing/media_router.h"
#include "media/registry.h"

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace playlist {
class IPlaylistStore;
} // namespace playlist

namespace media_library {

// 歌单总管接口。
//
// 所有歌单请求都从这里进：读、写、刷新。它是唯一知道「全局歌单 + 各库歌单」
// 如何拼在一起的层。实现的边界：
//   - 全局歌单（ref.library_id 为空）由管理器自己的存储维护，可跨库收曲；
//   - 库内歌单按 ref.library_id 找到库，读走 PlaylistReader、写走
//     PlaylistWriter；管理器不做跨库事务、不合并两个库的歌单内容；
//   - 每次写只作用于一个歌单，单次调用内原子；
//   - 管理器本身无状态，状态在库和全局存储里。
//
// 列表合并顺序固定：全局歌单在前，其后按注册表顺序排列各库歌单。cursor 是
// 管理器签发的不透明串，调用方不得解析或跨接口复用。
// 一次调用完成多字段修改，成功时整体生效、失败不留部分修改。
// replace_tracks 非空时先整体替换曲目，再按 remove_indices 删除，
// 最后把 add_tracks 追加到末尾。
struct PlaylistEdit {
  std::optional<std::string> name;
  std::optional<std::string> description;
  std::optional<std::vector<TrackRef>> replace_tracks;
  std::vector<TrackRef> add_tracks;
  std::vector<std::size_t> remove_indices; // 升序且不重复
};

class IPlaylistDirectory {
public:
  virtual ~IPlaylistDirectory() = default;

  virtual Result<RoutedPage<PlaylistSummary>>
  list_playlists(const PageRequest &page, const CallContext &ctx) = 0;

  // 只列指定库的歌单（单源），语义与 MediaRouter::list_playlists 一致；
  // library_id 必须非空。
  virtual Result<Sourced<Page<Playlist>>>
  list_library_playlists(const std::string &library_id,
                         const PageRequest &page,
                         const CallContext &ctx) = 0;

  virtual Result<Sourced<Playlist>>
  get_playlist(const PlaylistRef &ref, const CallContext &ctx) = 0;

  // 解析歌单封面描述符。全局歌单先看持久化的 artwork_ref，再按曲目顺序
  // 回退；库内歌单交给路由层。找不到任何可用封面返回 NotFound。
  virtual Result<Sourced<ArtworkRef>>
  resolve_playlist_artwork(const PlaylistRef &ref,
                           const CallContext &ctx) = 0;

  // library_id 为空表示创建全局歌单；否则必须有对应库且该库声明 PlaylistWrite。
  virtual Result<Sourced<Playlist>>
  create_playlist(const std::string &library_id, const std::string &name,
                  const std::string &description, const CallContext &ctx) = 0;

  virtual Result<Sourced<Playlist>>
  rename_playlist(const PlaylistRef &ref, const std::string &name,
                  const CallContext &ctx) = 0;

  virtual Status delete_playlist(const PlaylistRef &ref,
                                 const CallContext &ctx) = 0;

  // position 为空表示追加到末尾。
  virtual Result<Sourced<Playlist>>
  add_tracks(const PlaylistRef &ref, const std::vector<TrackRef> &tracks,
             std::optional<std::size_t> position,
             const CallContext &ctx) = 0;

  // indices 按升序解释；任一越界则整次失败，不产生部分修改。
  virtual Result<Sourced<Playlist>>
  remove_tracks(const PlaylistRef &ref,
                const std::vector<std::size_t> &indices,
                const CallContext &ctx) = 0;

  virtual Result<Sourced<Playlist>>
  move_track(const PlaylistRef &ref, std::size_t from, std::size_t to,
             const CallContext &ctx) = 0;

  virtual Result<Sourced<Playlist>>
  clear_playlist(const PlaylistRef &ref, const CallContext &ctx) = 0;

  // 批量修改：命名、描述、替换/删除/追加曲目在一次调用内完成。
  // 全局歌单原子落盘；库内歌单当前没有原子更新能力，返回 Unsupported。
  virtual Result<Sourced<Playlist>>
  update_playlist(const PlaylistRef &ref, const PlaylistEdit &edit,
                  const CallContext &ctx) = 0;

  // 让指定库重读自己的歌单来源。空 library_id（全局）没有可刷新来源，返回
  // Unsupported；刷新不归 PlaylistWriter，也不由本接口承诺跨库刷新。
  virtual Status refresh_playlists(const std::string &library_id,
                                   const CallContext &ctx) = 0;
};

// 创建默认实现。具体实现类型不在此暴露，调用方只依赖上面的接口。
// store 提供全局歌单（ref.library_id 为空）的持久化；media_router 用于按曲目
// 引用补全全局歌单条目的实时元数据，可为空（为空时退回持久化快照）。
std::shared_ptr<IPlaylistDirectory> make_playlist_directory(
    std::shared_ptr<LibraryRegistry> registry,
    std::shared_ptr<playlist::IPlaylistStore> store,
    std::shared_ptr<MediaRouter> media_router = nullptr);

} // namespace media_library

#endif // MEDIA_LIBRARY_PLAYLIST_DIRECTORY_H
