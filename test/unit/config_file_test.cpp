// FileConfigPersister 的文件级测试。
//
// 覆盖：保留未知顶层字段 / db.sql、整体替换 libraries、标准排版、原子写、
// 目标文件不存在或非法时不创建/不覆盖。

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <thread>

#include <sys/stat.h>
#include <unistd.h>

#include "core/config.h"
#include "core/config_file.h"
#include "core/json_util.h"

namespace {

namespace fs = std::filesystem;

class TempDir {
public:
  TempDir() {
    static int counter = 0;
    path = fs::temp_directory_path() /
           ("musicd-config-file-" + std::to_string(::getpid()) + "-" +
            std::to_string(counter++));
    std::error_code ec;
    fs::remove_all(path, ec);
    fs::create_directories(path);
  }

  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }

  fs::path path;
};

std::string read_text(const fs::path &path) {
  std::ifstream input(path, std::ios::binary);
  std::string text;
  input >> std::noskipws;
  char ch = 0;
  while (input.get(ch)) {
    text.push_back(ch);
  }
  return text;
}

void write_text(const fs::path &path, const std::string &text) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << text;
}

void wait_until(const std::function<bool()> &predicate) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  FAIL() << "condition not reached before timeout";
}

config::LibraryConfig local_library() {
  config::LocalLibraryConfig options;
  options.id = "local-main";
  options.playlist_dir = "./playlists2";
  options.storage_host = "10.0.0.9";
  return config::LibraryConfig{"local", "local-main", "本地音乐", true,
                               std::move(options)};
}

config::LibraryConfig netease_library() {
  config::NeteaseConfig options;
  options.id = "netease-main";
  options.enabled = true;
  options.api_base = "http://127.0.0.1:3001";
  options.cookie = "MUSIC_U=abc; __csrf=xyz";
  return config::LibraryConfig{"netease", "netease-main", "网易云", true,
                               std::move(options)};
}

config::Config sample_config() {
  config::Config config;
  config.port = 1234;
  config.static_dir = "web2";
  config.plugins_dir = "plugins2";
  config.strict_plugins = true;
  config.database.postgres.url = "postgresql://new-host:5432/music";
  config.database.postgres.user = "new-user";
  config.libraries = {local_library(), netease_library()};
  config.library_priority = {
      {"metadata", {{"local-main", 10}, {"netease-main", 20}}}};
  return config;
}

const char *kOriginal = R"({
  "db_path": "./music.db",
  "unknown_top": {"keep": true},
  "db": {
    "sql": {"path": "./music.db"},
    "PostgreSQL": {
      "url": "postgresql://old-host:5432/music",
      "user": "old-user",
      "password": "old-pass",
      "dbname": "music"
    }
  },
  "static_dir": "old-web",
  "main_port": 1,
  "libraries": [
    {"id": "old", "type": "local", "display_name": "old"}
  ]
}
)";

TEST(ConfigFileTest, WritesStandardFormatAndPreservesUnknownFields) {
  TempDir dir;
  const fs::path target = dir.path / "config.json";
  write_text(target, kOriginal);

  {
    config::FileConfigPersister persister(target, std::chrono::milliseconds{5});
    ASSERT_TRUE(persister.save(
        std::make_shared<const config::Config>(sample_config())).ok());
    wait_until([&] {
      return read_text(target).find("\"main_port\": 1234") != std::string::npos;
    });
  }

  const std::string text = read_text(target);
  EXPECT_EQ(text.rfind("{\n  \"db\": {\n", 0), 0u);
  EXPECT_EQ(text.back(), '\n');
  EXPECT_EQ(text.find("\"options_json\""), std::string::npos);

  const Json::Value root = json_util::parseOrNull(text);
  ASSERT_TRUE(root.isObject());
  EXPECT_EQ(root["db_path"].asString(), "./music.db");
  EXPECT_TRUE(root["unknown_top"]["keep"].asBool());
  EXPECT_EQ(root["plugins_dir"].asString(), "plugins2");
  EXPECT_TRUE(root["strict_plugins"].asBool());
  EXPECT_EQ(root["db"]["sql"]["path"].asString(), "./music.db");
  EXPECT_EQ(root["db"]["PostgreSQL"]["url"].asString(),
            "postgresql://new-host:5432/music");
  EXPECT_EQ(root["db"]["PostgreSQL"]["user"].asString(), "new-user");
  ASSERT_EQ(root["libraries"].size(), 2u);
  EXPECT_EQ(root["libraries"][0]["id"].asString(), "local-main");
  EXPECT_EQ(root["libraries"][1]["id"].asString(), "netease-main");
  EXPECT_EQ(root["libraries"][1]["cookie"].asString(),
            "MUSIC_U=abc; __csrf=xyz");
  EXPECT_TRUE(root["library_priority"].isObject());
  EXPECT_EQ(root["library_priority"]["metadata"]["local-main"].asInt(), 10);
  EXPECT_EQ(root["library_priority"]["metadata"]["netease-main"].asInt(), 20);
}

TEST(ConfigFileTest, PreservesExistingFileMode) {
  TempDir dir;
  const fs::path target = dir.path / "config.json";
  write_text(target, kOriginal);
  ASSERT_EQ(::chmod(target.c_str(), 0640), 0);

  {
    config::FileConfigPersister persister(target, std::chrono::milliseconds{5});
    ASSERT_TRUE(persister.save(
        std::make_shared<const config::Config>(sample_config())).ok());
    wait_until([&] {
      return read_text(target).find("\"main_port\": 1234") != std::string::npos;
    });
  }

  struct stat info {};
  ASSERT_EQ(::stat(target.c_str(), &info), 0);
  EXPECT_EQ(info.st_mode & 0777, 0640);
}

TEST(ConfigFileTest, MissingTargetIsNotCreated) {
  TempDir dir;
  const fs::path target = dir.path / "missing.json";

  {
    config::FileConfigPersister persister(target, std::chrono::milliseconds{5});
    ASSERT_TRUE(persister.save(
        std::make_shared<const config::Config>(sample_config())).ok());
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }

  EXPECT_FALSE(fs::exists(target));
}

TEST(ConfigFileTest, InvalidOriginalJsonIsNotOverwritten) {
  TempDir dir;
  const fs::path target = dir.path / "config.json";
  write_text(target, "not json");

  {
    config::FileConfigPersister persister(target, std::chrono::milliseconds{5});
    ASSERT_TRUE(persister.save(
        std::make_shared<const config::Config>(sample_config())).ok());
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }

  EXPECT_EQ(read_text(target), "not json");
}

} // namespace
