// 跨 Lua 枚举注入测试。
//
// 覆盖三件事：
// 1. 7 个跨边界枚举的 C++ name()/parse_*() 完整性与未知值语义；
// 2. host.enums 的形状、只读性与遍历行为；
// 3. core 枚举不依赖 media 模块，media 枚举只在安装后出现。

#include "core/error.h"
#include "media/domain.h"
#include "media/library.h"
#include "media/registry.h"
#include "media/source_ref.h"
#include "media/stream_resolve.h"
#include "plugin/media/media_library_module.h"
#include "plugin/plugin_host.h"

#include <gtest/gtest.h>

#include <unistd.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace fs = std::filesystem;

using media_library::CapabilityId;
using media_library::EntityType;
using media_library::LyricItemKind;
using media_library::LyricsMode;
using media_library::StreamIntent;
using musicd::ErrorCode;
using musicd::RestrictionCode;
using musicd::plugin::MediaLibraryModule;
using musicd::plugin::PluginHost;
using musicd::plugin::PluginHostOptions;

class TempTree {
public:
  TempTree() {
    static std::atomic<int> counter{0};
    path_ = fs::temp_directory_path() /
            ("musicd_lua_enums_test_" + std::to_string(::getpid()) + "_" +
             std::to_string(counter.fetch_add(1)));
    std::error_code ec;
    fs::remove_all(path_, ec);
    fs::create_directories(path_, ec);
  }

  ~TempTree() {
    std::error_code ec;
    fs::remove_all(path_, ec);
  }

  TempTree(const TempTree &) = delete;
  TempTree &operator=(const TempTree &) = delete;

  const fs::path &path() const { return path_; }

  void add_plugin(const std::string &id, const std::string &body) const {
    const fs::path directory = path_ / id;
    std::error_code ec;
    fs::create_directories(directory, ec);
    std::ofstream manifest(directory / "manifest.json",
                           std::ios::binary | std::ios::trunc);
    manifest << R"({"id": ")" << id << R"(", "entry": "main.lua"})";
    manifest.close();
    std::ofstream entry(directory / "main.lua",
                        std::ios::binary | std::ios::trunc);
    entry << "function setup(host, settings)\n" << body << "\nend\n";
    entry.close();
  }

private:
  fs::path path_;
};

PluginHostOptions options_for(
    const TempTree &tree,
    std::vector<std::shared_ptr<musicd::plugin::PluginHostModule>> modules = {}) {
  PluginHostOptions options;
  options.plugins_dir = tree.path();
  options.modules = std::move(modules);
  return options;
}

std::shared_ptr<MediaLibraryModule> make_media_module() {
  auto registry = media_library::make_library_registry();
  return std::make_shared<MediaLibraryModule>(registry);
}

std::string first_error(const musicd::plugin::LoadResult &result) {
  if (result.errors.empty()) {
    return "";
  }
  std::string out;
  for (const auto &error : result.errors) {
    if (!out.empty()) {
      out += "; ";
    }
    out += error;
  }
  return out;
}

} // namespace

// ---------------------------------------------------------------------------
// C++ 映射完整性
// ---------------------------------------------------------------------------

TEST(LuaEnumsTest, ErrorCodeNameAndParseRoundTrip) {
  const std::string_view wires[] = {
      "invalid_request", "not_found",       "auth_required",
      "permission_denied", "unsupported",   "provider_unavailable",
      "timeout",         "rate_limited",    "playback_expired",
      "conflict",        "cancelled",       "internal"};
  std::size_t count = 0;
  for (const std::string_view wire : wires) {
    const ErrorCode code = musicd::parse_error_code(wire);
    EXPECT_EQ(musicd::error_code_name(code), wire) << wire;
    ++count;
  }
  EXPECT_EQ(count, 12u);
  // 未知值归 Internal，显式 internal 也落在同一成员。
  EXPECT_EQ(musicd::parse_error_code("bogus"), ErrorCode::Internal);
  EXPECT_EQ(musicd::parse_error_code("internal"), ErrorCode::Internal);
  EXPECT_EQ(musicd::error_code_name(ErrorCode::Internal), "internal");
}

TEST(LuaEnumsTest, RestrictionCodeNameAndParseRoundTrip) {
  const std::string_view wires[] = {
      "auth_required",  "permission_denied",   "region_blocked",
      "vip_required",   "copyright_unavailable", "account_restricted",
      "age_restricted", "quality_unavailable", "unknown"};
  std::size_t count = 0;
  for (const std::string_view wire : wires) {
    const RestrictionCode code = musicd::parse_restriction_code(wire);
    EXPECT_EQ(musicd::restriction_code_name(code), wire) << wire;
    ++count;
  }
  EXPECT_EQ(count, 9u);
  // 未知值归 Unknown。
  EXPECT_EQ(musicd::parse_restriction_code("bogus"), RestrictionCode::Unknown);
  EXPECT_EQ(musicd::restriction_code_name(RestrictionCode::Unknown), "unknown");
}

TEST(LuaEnumsTest, EntityTypeNameAndParseRoundTrip) {
  const std::pair<EntityType, std::string_view> cases[] = {
      {EntityType::Track, "track"},
      {EntityType::Album, "album"},
      {EntityType::Artist, "artist"},
      {EntityType::AlbumArtist, "album_artist"},
      {EntityType::Playlist, "playlist"}};
  for (const auto &[member, wire] : cases) {
    EXPECT_EQ(media_library::entity_type_name(member), wire);
    const auto parsed = media_library::parse_entity_type(wire);
    ASSERT_TRUE(parsed.has_value()) << wire;
    EXPECT_EQ(*parsed, member);
  }
  EXPECT_FALSE(media_library::parse_entity_type("bogus").has_value());
}

TEST(LuaEnumsTest, LyricsModeNameAndParseRoundTrip) {
  const std::pair<LyricsMode, std::string_view> cases[] = {
      {LyricsMode::WordSynced, "word_synced"},
      {LyricsMode::LineSynced, "line_synced"},
      {LyricsMode::Unsynced, "unsynced"},
      {LyricsMode::HasTranslation, "has_translation"},
      {LyricsMode::HasRomanization, "has_romanization"},
      {LyricsMode::HasBackground, "has_background"}};
  for (const auto &[member, wire] : cases) {
    EXPECT_EQ(media_library::lyrics_mode_name(member), wire);
    const auto parsed = media_library::parse_lyrics_mode(wire);
    ASSERT_TRUE(parsed.has_value()) << wire;
    EXPECT_EQ(*parsed, member);
  }
  EXPECT_FALSE(media_library::parse_lyrics_mode("bogus").has_value());
}

TEST(LuaEnumsTest, LyricItemKindNameAndParseRoundTrip) {
  const std::pair<LyricItemKind, std::string_view> cases[] = {
      {LyricItemKind::Text, "text"},
      {LyricItemKind::Word, "word"},
      {LyricItemKind::Ruby, "ruby"},
      {LyricItemKind::Background, "background"},
      {LyricItemKind::Translation, "translation"},
      {LyricItemKind::Romanization, "romanization"}};
  for (const auto &[member, wire] : cases) {
    EXPECT_EQ(media_library::lyric_item_kind_name(member), wire);
    const auto parsed = media_library::parse_lyric_item_kind(wire);
    ASSERT_TRUE(parsed.has_value()) << wire;
    EXPECT_EQ(*parsed, member);
  }
  EXPECT_FALSE(media_library::parse_lyric_item_kind("bogus").has_value());
}

TEST(LuaEnumsTest, CapabilityNameAndParseRoundTrip) {
  const std::string_view wires[] = {
      "catalog_read",  "catalog_list",  "search",        "stream_resolve",
      "lyrics_read",   "artwork_read",  "info_read",     "playlist_read",
      "playlist_write", "favorite_read", "favorite_write", "library_write",
      "auth"};
  std::size_t count = 0;
  for (const std::string_view wire : wires) {
    const auto parsed = media_library::parse_capability(wire);
    ASSERT_TRUE(parsed.has_value()) << wire;
    EXPECT_EQ(media_library::capability_name(*parsed), wire) << wire;
    ++count;
  }
  EXPECT_EQ(count, 13u);
  EXPECT_FALSE(media_library::parse_capability("bogus").has_value());
}

TEST(LuaEnumsTest, StreamIntentNameAndParseRoundTrip) {
  EXPECT_EQ(media_library::stream_intent_name(StreamIntent::MetadataOnly),
            "metadata_only");
  EXPECT_EQ(media_library::stream_intent_name(StreamIntent::OpenStream),
            "open_stream");
  EXPECT_EQ(media_library::parse_stream_intent("metadata_only"),
            StreamIntent::MetadataOnly);
  EXPECT_EQ(media_library::parse_stream_intent("open_stream"),
            StreamIntent::OpenStream);
  EXPECT_FALSE(media_library::parse_stream_intent("bogus").has_value());
  // 名称映射对越界值兜底为 metadata_only。
  EXPECT_EQ(media_library::stream_intent_name(static_cast<StreamIntent>(99)),
            "metadata_only");
}

// ---------------------------------------------------------------------------
// Lua 注入：core 枚举
// ---------------------------------------------------------------------------

TEST(LuaEnumsTest, CoreEnumsAvailableWithoutMediaModule) {
  TempTree tree;
  tree.add_plugin("core", R"(
    assert(type(host.enums) == "table", "host.enums 缺失")
    assert(type(host.enums.error_code) == "table")
    assert(type(host.enums.restriction_code) == "table")
    assert(host.enums.error_code.not_found == "not_found")
    assert(host.enums.error_code.invalid_request == "invalid_request")
    assert(host.enums.error_code.internal == "internal")
    assert(host.enums.restriction_code.auth_required == "auth_required")
    assert(host.enums.restriction_code.unknown == "unknown")
    -- 没有 media 模块时，media 的枚举不应出现。
    assert(host.enums.entity_type == nil)
    assert(host.enums.capability_id == nil)
    assert(host.enums.stream_intent == nil)
  )");

  PluginHost host(options_for(tree));
  const auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << first_error(result.value());
  EXPECT_TRUE(result.value().errors.empty())
      << first_error(result.value());
}

TEST(LuaEnumsTest, CoreEnumsAreReadOnly) {
  TempTree tree;
  tree.add_plugin("readonly", R"(
    local function must_fail(what, fn)
      local ok, err = pcall(fn)
      assert(not ok, what .. " 应失败")
      assert(type(err) == "string" and err ~= "", what .. " 缺少错误信息")
    end

    must_fail("改已有字段", function()
      host.enums.error_code.not_found = "x"
    end)
    must_fail("新增字段", function()
      host.enums.error_code.extra_key = "x"
    end)
    must_fail("删除字段", function()
      host.enums.error_code.not_found = nil
    end)
    must_fail("改枚举组", function()
      host.enums.extra_group = {}
    end)
    must_fail("rawset 改已有", function()
      rawset(host.enums.error_code, "not_found", "x")
    end)
    must_fail("rawset 新增", function()
      rawset(host.enums.error_code, "extra_key", "x")
    end)
    must_fail("setmetatable", function()
      setmetatable(host.enums.error_code, {})
    end)
    must_fail("嵌套污染", function()
      host.enums.restriction_code.unknown.child = 1
    end)

    -- 值保持原样，普通 rawset 语义未受影响。
    assert(host.enums.error_code.not_found == "not_found")
    assert(host.enums.restriction_code.unknown == "unknown")
    local plain = {}
    rawset(plain, "a", 1)
    assert(plain.a == 1)

    -- pairs 能遍历全部条目。
    local count = 0
    for key, value in pairs(host.enums.error_code) do
      assert(type(key) == "string" and type(value) == "string")
      assert(key == value)
      count = count + 1
    end
    assert(count == 12, "error_code 应有 12 个条目，实际 " .. tostring(count))
  )");

  PluginHost host(options_for(tree));
  const auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << first_error(result.value());
  EXPECT_TRUE(result.value().errors.empty())
      << first_error(result.value());
}

// ---------------------------------------------------------------------------
// Lua 注入：media 枚举
// ---------------------------------------------------------------------------

TEST(LuaEnumsTest, MediaEnumsInjectedWithMediaModule) {
  TempTree tree;
  tree.add_plugin("media", R"(
    local function check(group, expected)
      local table_value = host.enums[group]
      assert(type(table_value) == "table", group .. " 缺失")
      local seen = {}
      local count = 0
      for key, value in pairs(table_value) do
        assert(type(key) == "string" and type(value) == "string")
        assert(key == value, group .. "." .. key .. " 值不一致")
        seen[key] = true
        count = count + 1
      end
      assert(count == #expected, group .. " 条目数不匹配: " .. tostring(count))
      for _, name in ipairs(expected) do
        assert(seen[name], group .. "." .. name .. " 缺失")
      end
    end

    check("entity_type", { "track", "album", "artist", "album_artist", "playlist" })
    check("lyrics_mode", {
      "word_synced", "line_synced", "unsynced",
      "has_translation", "has_romanization", "has_background",
    })
    check("lyric_item_kind", {
      "text", "word", "ruby", "background", "translation", "romanization",
    })
    check("stream_intent", { "metadata_only", "open_stream" })
    check("capability_id", {
      "catalog_read", "catalog_list", "search", "stream_resolve",
      "lyrics_read", "artwork_read", "info_read", "playlist_read",
      "playlist_write", "favorite_read", "favorite_write", "library_write",
      "auth",
    })

    -- media 注入不能覆盖或丢掉 core 的两个表。
    assert(host.enums.error_code.not_found == "not_found")
    assert(host.enums.restriction_code.unknown == "unknown")

    local ok = pcall(function() host.enums.entity_type.track = "x" end)
    assert(not ok, "media 枚举表也应只读")
    assert(host.enums.entity_type.track == "track")
    local ok2 = pcall(function() rawset(host.enums.capability_id, "search", "x") end)
    assert(not ok2, "rawset 应拒绝 media 枚举表")
  )");

  auto modules = std::vector<std::shared_ptr<musicd::plugin::PluginHostModule>>{
      make_media_module()};
  PluginHost host(options_for(tree, std::move(modules)));
  const auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << first_error(result.value());
  EXPECT_TRUE(result.value().errors.empty())
      << first_error(result.value());
}

TEST(LuaEnumsTest, MediaEnumsReadOnlyForNestedTableAccess) {
  TempTree tree;
  tree.add_plugin("nested", R"(
    -- 枚举值是字符串，继续索引会得到 nil 并报错，不会产生可写子表。
    local ok = pcall(function() host.enums.entity_type.track.child = 1 end)
    assert(not ok, "字符串枚举值不应可写入")

    -- 重新赋值整个枚举组也应被拒绝。
    local ok2 = pcall(function() host.enums.entity_type = {} end)
    assert(not ok2, "枚举组应只读")
    assert(host.enums.entity_type.track == "track")
  )");

  auto modules = std::vector<std::shared_ptr<musicd::plugin::PluginHostModule>>{
      make_media_module()};
  PluginHost host(options_for(tree, std::move(modules)));
  const auto result = host.load_all();
  ASSERT_TRUE(result.ok()) << first_error(result.value());
  EXPECT_TRUE(result.value().errors.empty())
      << first_error(result.value());
}
