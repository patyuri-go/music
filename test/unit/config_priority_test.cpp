// library_priority 对象格式的配置解析与校验测试。
//
// 只读临时配置文件，不连数据库、不访问网络。

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

#include <unistd.h>

#include "core/config.h"

namespace {

namespace fs = std::filesystem;

class TempDir {
public:
  TempDir() {
    static int counter = 0;
    path = fs::temp_directory_path() /
           ("musicd-config-priority-" + std::to_string(::getpid()) + "-" +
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

std::string base_config(const std::string &library_priority,
                        const std::string &extra_local_fields = "") {
  return R"({
  "libraries": [
    {"type": "local", "id": "local-main", "display_name": "本地音乐")" +
         extra_local_fields + R"(}
  ],
  "library_priority": )" +
         library_priority + "\n}\n";
}

std::string load_text(const TempDir &dir, const std::string &text) {
  const fs::path file = dir.path / "config.json";
  std::ofstream out(file, std::ios::binary | std::ios::trunc);
  out << text;
  out.close();
  return file.string();
}

} // namespace

TEST(ConfigPriorityTest, LoadsObjectFormat) {
  TempDir dir;
  const std::string file = load_text(
      dir, base_config(R"({
        "metadata": {"local-main": 10},
        "search": {"local-main": 0}
      })"));

  const config::Config &loaded = config::load(file);
  ASSERT_EQ(loaded.library_priority.size(), 2u);
  ASSERT_EQ(loaded.library_priority.count("metadata"), 1u);
  EXPECT_EQ(loaded.library_priority.at("metadata").at("local-main"), 10);
  EXPECT_EQ(loaded.library_priority.at("search").at("local-main"), 0);
}

TEST(ConfigPriorityTest, AcceptsEmptyObjectAndEmptyAspect) {
  TempDir dir;
  const std::string file =
      load_text(dir, base_config(R"({"metadata": {}, "lyrics": {}})"));

  const config::Config &loaded = config::load(file);
  ASSERT_EQ(loaded.library_priority.size(), 2u);
  EXPECT_TRUE(loaded.library_priority.at("metadata").empty());
  EXPECT_TRUE(loaded.library_priority.at("lyrics").empty());
}

TEST(ConfigPriorityTest, IgnoresLegacyLibraryPriorityField) {
  TempDir dir;
  const std::string file = load_text(
      dir, base_config(R"({"metadata": {"local-main": 10}})",
                       R"(, "priority": 99)"));

  const config::Config &loaded = config::load(file);
  ASSERT_EQ(loaded.libraries.size(), 1u);
  EXPECT_EQ(loaded.library_priority.at("metadata").at("local-main"), 10);
}

TEST(ConfigPriorityTest, RejectsLegacyArrayFormat) {
  TempDir dir;
  const std::string file = load_text(
      dir, base_config(
               R"([{"aspect": "metadata", "priority": ["local-main"]}])"));

  EXPECT_THROW(config::load(file), std::runtime_error);
}

TEST(ConfigPriorityTest, RejectsUnknownAspect) {
  TempDir dir;
  const std::string file =
      load_text(dir, base_config(R"({"bogus": {"local-main": 1}})"));

  EXPECT_THROW(config::load(file), std::runtime_error);
}

TEST(ConfigPriorityTest, RejectsInvalidNumbers) {
  TempDir dir;
  const std::vector<std::string> invalid = {
      R"({"metadata": {"local-main": -1}})",
      R"({"metadata": {"local-main": 1000001}})",
      R"({"metadata": {"local-main": 1.5}})",
      R"({"metadata": {"local-main": "10"}})",
  };
  for (const std::string &priority : invalid) {
    const std::string file = load_text(dir, base_config(priority));
    EXPECT_THROW(config::load(file), std::runtime_error) << priority;
  }
}

TEST(ConfigPriorityTest, RejectsMissingLibraryReference) {
  TempDir dir;
  const std::string file =
      load_text(dir, base_config(R"({"metadata": {"ghost": 1}})"));

  EXPECT_THROW(config::load(file), std::runtime_error);
}

TEST(ConfigPriorityTest, IgnoresPriorityReferenceToIgnoredLibraryType) {
  TempDir dir;
  const std::string file = load_text(dir, R"({
  "libraries": [
    {"type": "local", "id": "local-main", "display_name": "本地音乐"},
    {"type": "legacy", "id": "legacy-main", "display_name": "Legacy",
     "enabled": true}
  ],
  "library_priority": {
    "metadata": {"local-main": 10, "legacy-main": 5},
    "lyrics": {"legacy-main": 5}
  }
})");

  const config::Config &loaded = config::load(file);
  ASSERT_EQ(loaded.libraries.size(), 1u);
  EXPECT_EQ(loaded.libraries[0].id, "local-main");
  ASSERT_EQ(loaded.library_priority.size(), 1u);
  ASSERT_EQ(loaded.library_priority.count("metadata"), 1u);
  ASSERT_EQ(loaded.library_priority.at("metadata").size(), 1u);
  EXPECT_EQ(loaded.library_priority.at("metadata").at("local-main"), 10);
}
