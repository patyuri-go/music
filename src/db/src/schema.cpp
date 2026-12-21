#include "db/schema.h"

#include "db/schema_pg.h"



#include <stdexcept>
#include <string>
#include <vector>

namespace schema {
namespace sql {

std::string placeholders(std::size_t count) {
  std::string out;
  out.reserve(count * 2);
  for (std::size_t i = 0; i < count; ++i) {
    if (i != 0) {
      out += ',';
    }
    out += '?';
  }
  return out;
}

namespace {

bool isPostgres(db::Dialect dialect) {
  return dialect == db::Dialect::Postgres;
}

} // namespace

std::string insertOrIgnore(db::Dialect dialect, std::string_view table,
                           std::string_view columns, std::size_t param_count) {
  std::string out;
  out.reserve(table.size() + columns.size() + param_count * 2 + 48);
  if (isPostgres(dialect)) {
    out += "INSERT INTO ";
  } else {
    out += "INSERT OR IGNORE INTO ";
  }
  out += table;
  out += '(';
  out += columns;
  out += ") VALUES (";
  out += placeholders(param_count);
  out += ')';
  if (isPostgres(dialect)) {
    // 无冲突目标 = 任何唯一约束冲突都跳过，语义等同 INSERT OR IGNORE。
    out += " ON CONFLICT DO NOTHING";
  }
  return out;
}

std::string upsertLyrics(db::Dialect dialect) {
  if (isPostgres(dialect)) {
    return "INSERT INTO track_lyrics(track_id, text, synced) VALUES (?, ?, ?) "
           "ON CONFLICT(track_id) DO UPDATE SET text = EXCLUDED.text, "
           "synced = EXCLUDED.synced";
  }
  return "INSERT OR REPLACE INTO track_lyrics(track_id, text, synced) "
         "VALUES (?, ?, ?)";
}

std::string nowExpr(db::Dialect dialect) {
  if (isPostgres(dialect)) {
    // 与 SQLite 的 localtime 保持一致：写进库里的仍是本地时间文本。
    return "to_char(now(), 'YYYY-MM-DD HH24:MI:SS')";
  }
  return "datetime('now','localtime')";
}

std::string likeOp(db::Dialect dialect) {
  return isPostgres(dialect) ? "ILIKE" : "LIKE";
}

std::string artistIdsSubquery(db::Dialect dialect, std::string_view table,
                              std::string_view key_column,
                              std::string_view outer_key) {
  std::string out;
  out.reserve(160);
  out += "(SELECT ";
  if (isPostgres(dialect)) {
    out += "string_agg(artist_id::text, ',' ORDER BY position)";
  } else {
    out += "group_concat(artist_id, ',')";
  }
  out += " FROM ";
  if (isPostgres(dialect)) {
    out += table;
  } else {
    // SQLite 的 group_concat 不保证聚合顺序，先排序再聚合。
    out += "(SELECT artist_id, position FROM ";
    out += table;
    out += " WHERE ";
    out += key_column;
    out += " = ";
    out += outer_key;
    out += " ORDER BY position, artist_id)";
  }
  if (isPostgres(dialect)) {
    out += " WHERE ";
    out += key_column;
    out += " = ";
    out += outer_key;
  }
  out += ')';
  return out;
}

std::string artistInsert(db::Dialect dialect) {
  return insertOrIgnore(dialect, "artist", "name", 1);
}

std::string artistsSearchByName(db::Dialect dialect) {
  return "SELECT * FROM artist WHERE name " + likeOp(dialect) +
         " ? ORDER BY name, id LIMIT ?";
}

std::string albumById(db::Dialect dialect) {
  return "SELECT a.*, " +
         artistIdsSubquery(dialect, "album_artist", "album_id", "a.id") +
         " FROM album a WHERE a.id = ?";
}

std::string albumsByArtist(db::Dialect dialect) {
  return "SELECT a.*, " +
         artistIdsSubquery(dialect, "album_artist", "album_id", "a.id") +
         " FROM album a JOIN album_artist aa ON aa.album_id = a.id "
         "WHERE aa.artist_id = ? ORDER BY a.name";
}

std::string albumsSearchByName(db::Dialect dialect) {
  return "SELECT a.*, " +
         artistIdsSubquery(dialect, "album_artist", "album_id", "a.id") +
         " FROM album a WHERE a.name " + likeOp(dialect) +
         " ? ORDER BY a.name, a.id LIMIT ?";
}

std::string albumUpsert(db::Dialect dialect) {
  return insertOrIgnore(dialect, "album", "name, artist_key", 2);
}

std::string albumArtistInsert(db::Dialect dialect) {
  return insertOrIgnore(dialect, "album_artist",
                        "album_id, artist_id, position", 3);
}

std::string trackById(db::Dialect dialect) {
  return "SELECT t.*, " +
         artistIdsSubquery(dialect, "track_artist", "track_id", "t.id") +
         " FROM track t WHERE t.id = ?";
}

std::string tracksByAlbum(db::Dialect dialect) {
  return "SELECT t.*, " +
         artistIdsSubquery(dialect, "track_artist", "track_id", "t.id") +
         " FROM track t WHERE t.album_id = ? ORDER BY t.disc_no, t.track_no";
}

std::string tracksByArtist(db::Dialect dialect) {
  return "SELECT t.*, " +
         artistIdsSubquery(dialect, "track_artist", "track_id", "t.id") +
         " FROM track t JOIN track_artist ta ON ta.track_id = t.id "
         "WHERE ta.artist_id = ? ORDER BY t.added_at DESC LIMIT ?";
}

std::string trackInsertWithEntity(db::Dialect dialect) {
  return "INSERT INTO track(title, album_id, disc_no, track_no, duration_ms, "
         "bitrate, sample_rate, channels, format, size_bytes, added_at, "
         "play_count, last_played, rating, entity_id) "
         "VALUES (?,?,?,?,?,?,?,?,?,?," +
         nowExpr(dialect) + ",0,NULL,0,?)";
}

std::string trackUpdateStats(db::Dialect dialect) {
  return "UPDATE track SET play_count = play_count + 1, last_played = " +
         nowExpr(dialect) + " WHERE id = ?";
}

std::string tracksRecent(db::Dialect dialect) {
  return "SELECT t.*, " +
         artistIdsSubquery(dialect, "track_artist", "track_id", "t.id") +
         " FROM track t WHERE t.id > ? "
         "ORDER BY t.added_at DESC, t.id DESC LIMIT ?";
}

std::string tracksByGenre(db::Dialect dialect) {
  return "SELECT t.*, " +
         artistIdsSubquery(dialect, "track_artist", "track_id", "t.id") +
         " FROM track t JOIN track_genre tg ON t.id = tg.track_id "
         "WHERE tg.genre_id = ? ORDER BY t.added_at DESC LIMIT ?";
}

std::string searchByTitle(db::Dialect dialect) {
  return "SELECT t.*, " +
         artistIdsSubquery(dialect, "track_artist", "track_id", "t.id") +
         " FROM track t WHERE t.title " + likeOp(dialect) +
         " ? ORDER BY t.added_at DESC, t.id LIMIT ?";
}

std::string recentPlays(db::Dialect dialect) {
  return "SELECT t.*, " +
         artistIdsSubquery(dialect, "track_artist", "track_id", "t.id") +
         " FROM track t JOIN play_event pe ON t.id = pe.track_id "
         "ORDER BY pe.played_at DESC LIMIT ?";
}

std::string trackArtistInsert(db::Dialect dialect) {
  return insertOrIgnore(dialect, "track_artist",
                        "track_id, artist_id, position", 3);
}

std::string genreInsert(db::Dialect dialect) {
  return insertOrIgnore(dialect, "genre", "name", 1);
}

std::string trackGenreInsert(db::Dialect dialect) {
  return insertOrIgnore(dialect, "track_genre", "track_id, genre_id", 2);
}

std::string trackLyricsUpsert(db::Dialect dialect) {
  return upsertLyrics(dialect);
}

} // namespace sql

std::vector<std::string> createStatements(db::Dialect dialect) {
  if (dialect == db::Dialect::Postgres) {
    return postgresCreateStatements();
  }
  return {
      "CREATE TABLE IF NOT EXISTS schema_version(version INTEGER NOT NULL)",
      "CREATE TABLE IF NOT EXISTS artist("
      "id INTEGER PRIMARY KEY,"
      "name TEXT NOT NULL UNIQUE,"
      "sort_name TEXT)",
      "CREATE TABLE IF NOT EXISTS album("
      "id INTEGER PRIMARY KEY,"
      "name TEXT NOT NULL,"
      "year INTEGER,"
      "artist_key TEXT NOT NULL DEFAULT '',"
      "entity_id TEXT,"
      "UNIQUE(name, artist_key))",
      "CREATE TABLE IF NOT EXISTS genre("
      "id INTEGER PRIMARY KEY,"
      "name TEXT NOT NULL UNIQUE)",
      "CREATE TABLE IF NOT EXISTS track("
      "id INTEGER PRIMARY KEY,"
      "title TEXT,"
      "album_id INTEGER REFERENCES album(id) ON DELETE SET NULL,"
      "disc_no INTEGER DEFAULT 1,"
      "track_no INTEGER,"
      "duration_ms INTEGER,"
      "bitrate INTEGER,"
      "sample_rate INTEGER,"
      "channels INTEGER,"
      "format TEXT,"
      "size_bytes INTEGER,"
      "added_at TEXT DEFAULT (datetime('now','localtime')),"
      "play_count INTEGER NOT NULL DEFAULT 0,"
      "last_played TEXT,"
      "rating INTEGER DEFAULT 0,"
      "entity_id TEXT NOT NULL)",
      "CREATE TABLE IF NOT EXISTS track_artist("
      "track_id INTEGER NOT NULL REFERENCES track(id) ON DELETE CASCADE,"
      "artist_id INTEGER NOT NULL REFERENCES artist(id) ON DELETE CASCADE,"
      "position INTEGER NOT NULL DEFAULT 0,"
      "PRIMARY KEY(track_id, artist_id))",
      "CREATE TABLE IF NOT EXISTS album_artist("
      "album_id INTEGER NOT NULL REFERENCES album(id) ON DELETE CASCADE,"
      "artist_id INTEGER NOT NULL REFERENCES artist(id) ON DELETE CASCADE,"
      "position INTEGER NOT NULL DEFAULT 0,"
      "PRIMARY KEY(album_id, artist_id))",
      "CREATE TABLE IF NOT EXISTS track_genre("
      "track_id INTEGER NOT NULL REFERENCES track(id) ON DELETE CASCADE,"
      "genre_id INTEGER NOT NULL REFERENCES genre(id) ON DELETE CASCADE,"
      "PRIMARY KEY(track_id, genre_id))",
      "CREATE TABLE IF NOT EXISTS track_lyrics("
      "track_id INTEGER PRIMARY KEY REFERENCES track(id) ON DELETE CASCADE,"
      "text TEXT NOT NULL DEFAULT '',"
      "synced INTEGER NOT NULL DEFAULT 0)",
      "CREATE TABLE IF NOT EXISTS playlist("
      "id INTEGER PRIMARY KEY,"
      "name TEXT NOT NULL,"
      "description TEXT,"
      "created_at TEXT DEFAULT (datetime('now','localtime')))",
      "CREATE TABLE IF NOT EXISTS playlist_track("
      "playlist_id INTEGER NOT NULL REFERENCES playlist(id) ON DELETE CASCADE,"
      "track_id INTEGER NOT NULL REFERENCES track(id) ON DELETE CASCADE,"
      "position INTEGER NOT NULL,"
      "PRIMARY KEY(playlist_id, position))",
      "CREATE TABLE IF NOT EXISTS play_event("
      "id INTEGER PRIMARY KEY,"
      "track_id INTEGER NOT NULL REFERENCES track(id) ON DELETE CASCADE,"
      "played_at TEXT DEFAULT (datetime('now','localtime')),"
      "seconds_played INTEGER)",
      "CREATE TABLE IF NOT EXISTS entity_link("
      "link_id INTEGER PRIMARY KEY AUTOINCREMENT,"
      "entity_type TEXT NOT NULL "
      "CHECK(entity_type IN ('track','album','artist','album_artist','playlist')),"
      "created_at TEXT NOT NULL DEFAULT (datetime('now','localtime')),"
      "updated_at TEXT,"
      "UNIQUE(link_id, entity_type))",
      "CREATE TABLE IF NOT EXISTS entity_link_member("
      "member_id INTEGER PRIMARY KEY AUTOINCREMENT,"
      "link_id INTEGER NOT NULL,"
      "library_id TEXT NOT NULL CHECK(length(library_id) > 0),"
      "entity_type TEXT NOT NULL "
      "CHECK(entity_type IN ('track','album','artist','album_artist','playlist')),"
      "entity_id TEXT NOT NULL CHECK(length(entity_id) > 0),"
      "confidence TEXT NOT NULL DEFAULT 'manual',"
      "verified INTEGER NOT NULL DEFAULT 1 CHECK(verified IN (0,1)),"
      "created_at TEXT NOT NULL DEFAULT (datetime('now','localtime')),"
      "updated_at TEXT,"
      "UNIQUE(library_id, entity_type, entity_id),"
      "UNIQUE(link_id, library_id),"
      "FOREIGN KEY(link_id, entity_type) "
      "REFERENCES entity_link(link_id, entity_type) ON DELETE CASCADE)",
      "CREATE TABLE IF NOT EXISTS entity_link_override("
      "link_id INTEGER NOT NULL,"
      "aspect TEXT NOT NULL "
      "CHECK(aspect IN ('metadata','lyrics','stream','artwork')),"
      "library_id TEXT NOT NULL,"
      "position INTEGER NOT NULL CHECK(position >= 0),"
      "created_at TEXT NOT NULL DEFAULT (datetime('now','localtime')),"
      "updated_at TEXT,"
      "PRIMARY KEY(link_id, aspect, library_id),"
      "UNIQUE(link_id, aspect, position),"
      "FOREIGN KEY(link_id, library_id) "
      "REFERENCES entity_link_member(link_id, library_id) ON DELETE CASCADE)",
      "CREATE INDEX IF NOT EXISTS idx_track_album ON track(album_id, disc_no, track_no)",
      "CREATE INDEX IF NOT EXISTS idx_track_added ON track(added_at)",
      "CREATE INDEX IF NOT EXISTS idx_track_artist_track ON track_artist(track_id)",
      "CREATE INDEX IF NOT EXISTS idx_track_artist_artist ON track_artist(artist_id)",
      "CREATE INDEX IF NOT EXISTS idx_album_artist_album ON album_artist(album_id)",
      "CREATE INDEX IF NOT EXISTS idx_album_artist_artist ON album_artist(artist_id)",
      "CREATE INDEX IF NOT EXISTS idx_play_event_time ON play_event(played_at)",
      "CREATE INDEX IF NOT EXISTS idx_entity_link_type ON entity_link(entity_type)",
  };
}

static void createEntityIdIndexes(db::Session &session) {
  session.exec(
      "CREATE INDEX IF NOT EXISTS idx_track_entity ON track(entity_id)");
  session.exec(
      "CREATE INDEX IF NOT EXISTS idx_album_entity ON album(entity_id)");
}

void migrate(db::Session &session) {
  for (const auto &statement : createStatements(db::Dialect::Sqlite)) {
    session.exec(statement);
  }

  bool hasVersion = false;
  int version = 0;
  {
    const db::ResultSet query = session.query(sql::kSchemaVersion);
    if (!query.rows.empty()) {
      hasVersion = true;
      version = static_cast<int>(
          std::get<std::int64_t>(query.rows.front().front().value));
    }
  }

  if (!hasVersion) {
    session.exec("INSERT INTO schema_version(version) VALUES (" +
                 std::to_string(kVersion) + ")");
    createEntityIdIndexes(session);
    return;
  }

  if (version == kVersion) {
    return;
  }
  throw std::runtime_error("数据库 schema 版本为 " + std::to_string(version) +
                           "，与本程序支持的 " + std::to_string(kVersion) +
                           " 不一致，拒绝启动");
}

} // namespace schema
