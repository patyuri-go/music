#include "playlist/playlist.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <random>
#include <sstream>

#include "core/config.h"
#include <json/json.h>

#include "core/json_util.h"

namespace playlist {
namespace {

namespace fs = std::filesystem;

std::mutex g_mutex;
std::map<std::string, StoredPlaylist> g_playlists;

std::string makeId() {
  static std::mutex rng_mu;
  static std::mt19937_64 rng(std::random_device{}());
  std::lock_guard<std::mutex> lock(rng_mu);
  char buf[33];
  std::snprintf(buf, sizeof(buf), "%016llx%016llx",
                static_cast<unsigned long long>(rng()),
                static_cast<unsigned long long>(rng()));
  return std::string(buf);
}

fs::path dirPath() {
  fs::path dir = config::LocalLibraryConfig{}.playlist_dir;
  for (const auto &library : config::get().libraries) {
    if (library.type != "local") {
      continue;
    }
    if (const auto *local =
            std::get_if<config::LocalLibraryConfig>(&library.options)) {
      dir = local->playlist_dir;
    }
    break;
  }
  std::error_code ec;
  fs::create_directories(dir, ec);
  return dir;
}

fs::path filePath(const std::string &id) {
  return dirPath() / (id + ".json");
}

// 能作为封面描述符的实体类型。歌单本身也可以（例如网易云歌单封面）。
bool can_own_artwork(media_library::EntityType type) {
  switch (type) {
  case media_library::EntityType::Track:
  case media_library::EntityType::Album:
  case media_library::EntityType::Artist:
  case media_library::EntityType::AlbumArtist:
  case media_library::EntityType::Playlist:
    return true;
  default:
    return false;
  }
}

// 歌单文件使用固定的可读排版（与
// playlists/afb2fdfc6bb6d82028bd519ac4fdbd77.json
// 一致）：两空格缩进、字段按语义顺序、UTF-8 原样、末尾换行。
// jsoncpp 的 Value 内部按 key 排序，无法输出这种顺序，所以这里手工拼装文本，
// 字符串转义交给 json_util::quote。
std::string toJson(const StoredPlaylist &p) {
  std::string out;
  out += "{\n";
  out += "  \"id\": " + json_util::quote(p.id) + ",\n";
  out += "  \"name\": " + json_util::quote(p.name) + ",\n";
  out += "  \"description\": " + json_util::quote(p.description) + ",\n";
  if (!p.artwork_ref.empty()) {
    out += "  \"artwork_ref\": " + json_util::quote(p.artwork_ref) + ",\n";
  }
  if (p.songs.empty()) {
    out += "  \"songs\": []\n";
  } else {
    out += "  \"songs\": [\n";
    for (std::size_t i = 0; i < p.songs.size(); ++i) {
      const StoredSong &s = p.songs[i];
      out += "    {\n";
      out += "      \"ref\": " +
             json_util::quote(media_library::to_string(s.ref)) + ",\n";
      out += "      \"title\": " + json_util::quote(s.title) + ",\n";
      out += "      \"artist\": " + json_util::quote(s.artist) + ",\n";
      out += "      \"album\": " + json_util::quote(s.album) + ",\n";
      out += "      \"album_artist\": " + json_util::quote(s.album_artist);
      if (s.duration_ms.has_value()) {
        out += ",\n      \"duration_ms\": " + std::to_string(*s.duration_ms);
      }
      out += "\n    }";
      if (i + 1 < p.songs.size()) {
        out += ",";
      }
      out += "\n";
    }
    out += "  ]\n";
  }
  out += "}\n";
  return out;
}

bool saveLocked(const StoredPlaylist &p) {
  std::ofstream out(filePath(p.id), std::ios::binary | std::ios::trunc);
  if (!out) {
    return false;
  }
  out << toJson(p);
  return static_cast<bool>(out);
}

bool parseFile(const fs::path &path, StoredPlaylist &out) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return false;
  }
  std::stringstream buffer;
  buffer << in.rdbuf();
  const Json::Value root = json_util::parseOrNull(buffer.str());
  if (!root.isObject()) {
    return false;
  }
  out.id = root.isMember("id") ? root["id"].asString() : path.stem().string();
  if (out.id.empty()) {
    return false;
  }
  out.name = root.isMember("name") ? root["name"].asString() : out.id;
  out.description =
      root.isMember("description") ? root["description"].asString() : "";
  out.artwork_ref.clear();
  if (root.isMember("artwork_ref") && root["artwork_ref"].isString()) {
    const auto ref = media_library::parse_ref(root["artwork_ref"].asString());
    if (ref && can_own_artwork(ref->entity_type)) {
      out.artwork_ref = media_library::to_string(*ref);
    }
  }
  out.songs.clear();
  if (!root.isMember("songs") || !root["songs"].isArray()) {
    return true;
  }
  for (const Json::Value &node : root["songs"]) {
    if (!node.isObject() || !node.isMember("ref") ||
        !node["ref"].isString()) {
      continue;
    }
    StoredSong song;
    const auto ref = media_library::parse_ref(node["ref"].asString());
    if (!ref) {
      continue;
    }
    song.ref = *ref;
    const auto assign_text = [&node](const char *key, std::string &target) {
      if (!node.isMember(key) || !node[key].isString()) {
        return;
      }
      const std::string value = node[key].asString();
      if (!value.empty()) {
        target = value;
      }
    };
    assign_text("title", song.title);
    assign_text("artist", song.artist);
    assign_text("album", song.album);
    assign_text("album_artist", song.album_artist);
    if (node.isMember("duration_ms")) {
      song.duration_ms = node["duration_ms"].asInt64();
    }
    out.songs.push_back(std::move(song));
  }
  return true;
}

Result<StoredPlaylist> failure(media_library::ErrorCode code,
                               const std::string &message) {
  return Result<StoredPlaylist>::failure(
      media_library::Error::make(code, message));
}

class JsonPlaylistStore final : public IPlaylistStore {
public:
  Status load() override {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_playlists.clear();
    const fs::path dir = dirPath();
    std::error_code ec;
    if (!fs::exists(dir, ec)) {
      return Status::success();
    }
    for (const auto &entry : fs::directory_iterator(dir, ec)) {
      if (!entry.is_regular_file()) {
        continue;
      }
      if (entry.path().extension() != ".json") {
        continue;
      }
      StoredPlaylist item;
      if (parseFile(entry.path(), item)) {
        g_playlists[item.id] = std::move(item);
      }
    }
    return Status::success();
  }

  Result<std::vector<StoredPlaylist>> list() const override {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::vector<StoredPlaylist> out;
    out.reserve(g_playlists.size());
    for (const auto &kv : g_playlists) {
      out.push_back(kv.second);
    }
    std::sort(out.begin(), out.end(),
              [](const StoredPlaylist &a, const StoredPlaylist &b) {
                return a.name < b.name;
              });
    return Result<std::vector<StoredPlaylist>>::success(std::move(out));
  }

  Result<StoredPlaylist> get(const std::string &id) const override {
    std::lock_guard<std::mutex> lock(g_mutex);
    const auto it = g_playlists.find(id);
    if (it == g_playlists.end()) {
      return failure(media_library::ErrorCode::NotFound, "playlist not found");
    }
    return Result<StoredPlaylist>::success(it->second);
  }

  Result<StoredPlaylist> create(const std::string &name,
                                const std::string &description) override {
    std::lock_guard<std::mutex> lock(g_mutex);
    StoredPlaylist p;
    p.id = makeId();
    p.name = name;
    p.description = description;
    if (!saveLocked(p)) {
      return failure(media_library::ErrorCode::Internal,
                     "cannot write playlist file");
    }
    g_playlists[p.id] = p;
    return Result<StoredPlaylist>::success(std::move(p));
  }

  Result<StoredPlaylist> rename(const std::string &id,
                                const std::string &name) override {
    std::lock_guard<std::mutex> lock(g_mutex);
    const auto it = g_playlists.find(id);
    if (it == g_playlists.end()) {
      return failure(media_library::ErrorCode::NotFound, "playlist not found");
    }
    StoredPlaylist next = it->second;
    next.name = name;
    if (!saveLocked(next)) {
      return failure(media_library::ErrorCode::Internal,
                     "cannot write playlist file");
    }
    it->second = std::move(next);
    return Result<StoredPlaylist>::success(it->second);
  }

  Status remove(const std::string &id) override {
    std::lock_guard<std::mutex> lock(g_mutex);
    const auto it = g_playlists.find(id);
    if (it == g_playlists.end()) {
      return Status::failure(
          media_library::Error::make(media_library::ErrorCode::NotFound,
                                     "playlist not found"));
    }
    g_playlists.erase(it);
    std::error_code ec;
    fs::remove(filePath(id), ec);
    return Status::success();
  }

  Result<StoredPlaylist>
  add_songs(const std::string &id, const std::vector<StoredSong> &songs,
            std::optional<std::size_t> position) override {
    std::lock_guard<std::mutex> lock(g_mutex);
    const auto it = g_playlists.find(id);
    if (it == g_playlists.end()) {
      return failure(media_library::ErrorCode::NotFound, "playlist not found");
    }
    StoredPlaylist next = it->second;
    // 首次写入曲目时顺手落下封面描述符：语义是“用本次新增的第一首歌”。
    if (next.artwork_ref.empty() && !songs.empty()) {
      next.artwork_ref = media_library::to_string(songs.front().ref);
    }
    std::size_t at = position.value_or(next.songs.size());
    if (at > next.songs.size()) {
      at = next.songs.size();
    }
    next.songs.insert(next.songs.begin() + static_cast<std::ptrdiff_t>(at),
                      songs.begin(), songs.end());
    if (!saveLocked(next)) {
      return failure(media_library::ErrorCode::Internal,
                     "cannot write playlist file");
    }
    it->second = std::move(next);
    return Result<StoredPlaylist>::success(it->second);
  }

  Result<StoredPlaylist>
  remove_songs(const std::string &id,
               const std::vector<std::size_t> &indices) override {
    std::lock_guard<std::mutex> lock(g_mutex);
    const auto it = g_playlists.find(id);
    if (it == g_playlists.end()) {
      return failure(media_library::ErrorCode::NotFound, "playlist not found");
    }
    StoredPlaylist next = it->second;
    std::size_t previous = next.songs.size();
    for (std::size_t index : indices) {
      if (index >= next.songs.size() || index >= previous) {
        return failure(media_library::ErrorCode::InvalidRequest,
                       "song index out of range");
      }
      previous = index;
    }
    for (auto pos = indices.rbegin(); pos != indices.rend(); ++pos) {
      next.songs.erase(next.songs.begin() + static_cast<std::ptrdiff_t>(*pos));
    }
    if (!saveLocked(next)) {
      return failure(media_library::ErrorCode::Internal,
                     "cannot write playlist file");
    }
    it->second = std::move(next);
    return Result<StoredPlaylist>::success(it->second);
  }

  Result<StoredPlaylist> move_song(const std::string &id, std::size_t from,
                                   std::size_t to) override {
    std::lock_guard<std::mutex> lock(g_mutex);
    const auto it = g_playlists.find(id);
    if (it == g_playlists.end()) {
      return failure(media_library::ErrorCode::NotFound, "playlist not found");
    }
    StoredPlaylist next = it->second;
    if (from >= next.songs.size() || to >= next.songs.size()) {
      return failure(media_library::ErrorCode::InvalidRequest,
                     "song index out of range");
    }
    StoredSong song = std::move(next.songs[from]);
    next.songs.erase(next.songs.begin() + static_cast<std::ptrdiff_t>(from));
    next.songs.insert(next.songs.begin() + static_cast<std::ptrdiff_t>(to),
                      std::move(song));
    if (!saveLocked(next)) {
      return failure(media_library::ErrorCode::Internal,
                     "cannot write playlist file");
    }
    it->second = std::move(next);
    return Result<StoredPlaylist>::success(it->second);
  }

  Result<StoredPlaylist> clear(const std::string &id) override {
    std::lock_guard<std::mutex> lock(g_mutex);
    const auto it = g_playlists.find(id);
    if (it == g_playlists.end()) {
      return failure(media_library::ErrorCode::NotFound, "playlist not found");
    }
    StoredPlaylist next = it->second;
    next.songs.clear();
    if (!saveLocked(next)) {
      return failure(media_library::ErrorCode::Internal,
                     "cannot write playlist file");
    }
    it->second = std::move(next);
    return Result<StoredPlaylist>::success(it->second);
  }

  Result<StoredPlaylist> update(const std::string &id,
                                const PlaylistUpdate &change) override {
    std::lock_guard<std::mutex> lock(g_mutex);
    const auto it = g_playlists.find(id);
    if (it == g_playlists.end()) {
      return failure(media_library::ErrorCode::NotFound, "playlist not found");
    }
    StoredPlaylist next = it->second;
    if (change.replace_songs.has_value()) {
      next.songs = *change.replace_songs;
      // 曲目整体替换后旧封面已失去意义，按新曲目重算。
      next.artwork_ref =
          next.songs.empty() ? std::string()
                             : media_library::to_string(next.songs.front().ref);
    }
    std::size_t previous = next.songs.size();
    for (std::size_t index : change.remove_indices) {
      if (index >= next.songs.size() || index >= previous) {
        return failure(media_library::ErrorCode::InvalidRequest,
                       "song index out of range");
      }
      previous = index;
    }
    for (auto pos = change.remove_indices.rbegin();
         pos != change.remove_indices.rend(); ++pos) {
      next.songs.erase(next.songs.begin() + static_cast<std::ptrdiff_t>(*pos));
    }
    if (!change.add_songs.empty()) {
      if (next.artwork_ref.empty()) {
        next.artwork_ref =
            media_library::to_string(change.add_songs.front().ref);
      }
      next.songs.insert(next.songs.end(), change.add_songs.begin(),
                        change.add_songs.end());
    }
    if (change.name.has_value()) {
      next.name = *change.name;
    }
    if (change.description.has_value()) {
      next.description = *change.description;
    }
    if (!saveLocked(next)) {
      return failure(media_library::ErrorCode::Internal,
                     "cannot write playlist file");
    }
    it->second = std::move(next);
    return Result<StoredPlaylist>::success(it->second);
  }
};

} // namespace

std::shared_ptr<IPlaylistStore> make_json_playlist_store() {
  return std::make_shared<JsonPlaylistStore>();
}

} // namespace playlist