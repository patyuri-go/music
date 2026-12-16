// 插件启动配置的解析与路径解析测试。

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
           ("musicd-config-plugins-" + std::to_string(::getpid()) + "-" +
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

void write_text(const fs::path &path, const std::string &text) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << text;
}

std::string config_with_plugins(const std::string &plugins_dir,
                                const std::string &strict_plugins) {
  return R"({
  "libraries": [
    {"type": "local", "id": "local-main", "display_name": "本地音乐"}
  ],
  "plugins_dir": )" + plugins_dir +
         R"(,
  "strict_plugins": )" +
         strict_plugins + "\n}\n";
}

TEST(ConfigPluginsTest, LoadsPluginFields) {
  TempDir dir;
  const fs::path file = dir.path / "config.json";
  write_text(file, config_with_plugins(R"("custom-plugins")", "true"));

  const config::Config &loaded = config::load(file.string());
  EXPECT_EQ(loaded.plugins_dir, fs::path("custom-plugins"));
  EXPECT_TRUE(loaded.strict_plugins);
}

TEST(ConfigPluginsTest, UsesDefaultsWhenFieldsAbsent) {
  TempDir dir;
  const fs::path file = dir.path / "config.json";
  write_text(file, R"({
  "libraries": [
    {"type": "local", "id": "local-main", "display_name": "本地音乐"}
  ]
}
)");

  const config::Config &loaded = config::load(file.string());
  EXPECT_EQ(loaded.plugins_dir, fs::path("plugins"));
  EXPECT_FALSE(loaded.strict_plugins);
}

TEST(ConfigPluginsTest, RejectsNonStringPluginsDir) {
  TempDir dir;
  const fs::path file = dir.path / "config.json";
  write_text(file, config_with_plugins("1", "false"));

  EXPECT_THROW(config::load(file.string()), std::runtime_error);
}

TEST(ConfigPluginsTest, RejectsNonBooleanStrictPlugins) {
  TempDir dir;
  const fs::path file = dir.path / "config.json";
  write_text(file, config_with_plugins(R"("plugins")", R"("true")"));

  EXPECT_THROW(config::load(file.string()), std::runtime_error);
}

TEST(ConfigPluginsTest, EmptyDirStaysEmpty) {
  EXPECT_TRUE(config::resolve_plugins_dir("config.json", fs::path{}).empty());
}

TEST(ConfigPluginsTest, AbsoluteDirIsNormalized) {
  const fs::path absolute = fs::temp_directory_path() / "musicd-plugins" /
                            ".." / "musicd-plugins";
  EXPECT_EQ(config::resolve_plugins_dir("config.json", absolute),
            (fs::temp_directory_path() / "musicd-plugins").lexically_normal());
}

TEST(ConfigPluginsTest, RelativeDirUsesConfigFileParent) {
  TempDir dir;
  const fs::path file = dir.path / "config.json";
  write_text(file, "{}");

  EXPECT_EQ(config::resolve_plugins_dir(file.string(), "plugins"),
            (dir.path / "plugins").lexically_normal());
}

TEST(ConfigPluginsTest, RelativeDirUsesCwdWhenConfigFileMissing) {
  TempDir dir;
  const fs::path missing = dir.path / "missing.json";

  EXPECT_EQ(config::resolve_plugins_dir(missing.string(), "plugins"),
            (fs::current_path() / "plugins").lexically_normal());
}

} // namespace
