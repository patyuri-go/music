// host.metadata 流式扫描模块的单元测试。
//
// 通过真实 PluginHost 加载临时 Lua 插件，验证字节 reader 调用元数据扫描时的
// 参数/句柄校验、能力预检、格式识别、默认字段、错误映射、取消、配额/队列
// 限制、所有权转移与生命周期清理。

#include "support/storage_metadata_test_support.h"

#include "plugin/metadata/metadata_module.h"
#include "plugin/storage/storage_module.h"

#include <gtest/gtest.h>

#include <memory>
#include <thread>

namespace {

using namespace plugin_storage_metadata_test;
using musicd::plugin::MetadataModule;
using musicd::plugin::StorageModule;

// ---------------------------------------------------------------------------
// 默认配置

TEST(PluginMetadataModuleTest, DefaultPoolAndQuotaOptions) {
  MetadataModule::Options metadata;
  EXPECT_EQ(metadata.scan_threads, 2u);
  EXPECT_EQ(metadata.scan_queue, 64u);
  EXPECT_EQ(metadata.max_pending_per_plugin, 16u);
}

// ---------------------------------------------------------------------------
// host.metadata.scan

TEST(PluginMetadataModuleTest, ScanValidatesArgsAndPreflightWithoutTransfer) {
  TempTree tree;
  auto support = std::make_shared<TestSupportModule>();
  auto metadata = std::make_shared<MetadataModule>();

  tree.add_plugin("demo", "demo", R"LUA(
    local EC = host.enums.error_code
    local function expect_invalid(...)
      local p, err = host.metadata.scan(...)
      assert(p == nil, "非法参数不应返回 pending")
      assert(type(err) == "table" and err.code == EC.invalid_request)
      assert(err.retryable == false)
      assert(type(err.message) == "string" and #err.message > 0)
    end
    expect_invalid()
    expect_invalid(host.bytes.reader("x"), "extra")
    expect_invalid(123)
    expect_invalid(nil)
    expect_invalid({})
    expect_invalid("abc")

    local plain = host.test.reader("abcd", {mode = "plain"})
    local p1, e1 = host.metadata.scan(plain)
    assert(p1 == nil and e1 ~= nil)
    assert(e1.code == EC.unsupported and e1.retryable == false)
    local chunk, rerr = plain:read(4):await()
    assert(chunk == "abcd" and rerr == nil)

    local meta_only = host.test.reader("abcd", {mode = "meta_only", seekable = true})
    local p2, e2 = host.metadata.scan(meta_only)
    assert(p2 == nil and e2 ~= nil)
    assert(e2.code == EC.unsupported and e2.retryable == false)
    local info = meta_only:info()
    assert(info.size_bytes == 4 and info.seekable == true)
    assert(meta_only:read(2):await() == "ab")

    local non_seekable = host.test.reader("abcd", {mode = "seek", seekable = false})
    local p3, e3 = host.metadata.scan(non_seekable)
    assert(p3 == nil and e3 ~= nil)
    assert(e3.code == EC.unsupported and e3.retryable == false)
    assert(non_seekable:info().seekable == false)
    assert(non_seekable:read(1):await() == "a")
    non_seekable:close()

    local closed = host.bytes.reader("abcd")
    assert(closed:close() == true)
    local p4, e4 = host.metadata.scan(closed)
    assert(p4 == nil and e4 ~= nil and e4.code == EC.invalid_request)

    local transferred = host.bytes.reader(host.test.fixtures.flac)
    local scan, serr = host.metadata.scan(transferred)
    assert(scan ~= nil and serr == nil)
    local dup, derr = host.metadata.scan(transferred)
    assert(dup == nil and derr ~= nil and derr.code == EC.invalid_request)
    local result, rerr2 = scan:await()
    assert(result ~= nil and rerr2 == nil and result.format == "flac")
    local again, aerr = scan:await()
    assert(again == nil and aerr ~= nil and aerr.code == EC.invalid_request)
  )LUA");

  PluginHost host(options_for(tree, {support, metadata}));
  expect_load_ok(host);
  ASSERT_GE(support->probe_count(), 3u);
  EXPECT_EQ(support->probe(0)->aborts.load(), 0);
  EXPECT_EQ(support->probe(1)->aborts.load(), 0);
  EXPECT_EQ(support->probe(2)->aborts.load(), 1); // 显式 close，不是 scan 中止
  host.close();
}

TEST(PluginMetadataModuleTest, ScanRejectsBusyReaderWithConflictWithoutTransfer) {
  TempTree tree;
  auto support = std::make_shared<TestSupportModule>();
  auto storage = std::make_shared<FakeStorage>();
  auto metadata = std::make_shared<MetadataModule>();
  auto probe = std::make_shared<ReaderShared>();
  probe->data = fixture_bytes("sample.flac");
  probe->size.store(static_cast<int64_t>(probe->data.size()));
  probe->gate = std::make_shared<WaitGate>();
  probe->block_reads = true;
  support->register_probe(probe);

  storage->set_opener(
      [probe](std::string_view, const OpenOptions &)
          -> musicd::Result<std::unique_ptr<IByteReader>> {
        return musicd::Result<std::unique_ptr<IByteReader>>::success(
            std::make_unique<SeekableTestReader>(probe));
      });

  tree.add_plugin("demo", "demo", R"LUA(
    local EC = host.enums.error_code
    local p = host.storage.open("00000000-0000-0000-0000-0000000000aa")
    assert(p ~= nil)
    local reader, err = p:await()
    assert(reader ~= nil and err == nil)
    local op = reader:read(4)
    assert(op ~= nil)
    local scan, serr = host.metadata.scan(reader)
    assert(scan == nil and serr ~= nil)
    assert(serr.code == EC.conflict and serr.retryable == false)
    -- 未转移：放行正在进行的读取后，原句柄仍可用于扫描。
    host.test.release_reads()
    local chunk, cerr = op:await()
    assert(chunk == "fLaC" and cerr == nil)
    local scan2, serr2 = host.metadata.scan(reader)
    assert(scan2 ~= nil and serr2 == nil)
    local meta, merr = scan2:await()
    assert(meta ~= nil and merr == nil and meta.format == "flac")
    local bad, berr = reader:read(1)
    assert(bad == nil and berr ~= nil and berr.code == EC.invalid_request)
  )LUA");

  auto module = std::make_shared<StorageModule>(storage);
  PluginHost host(options_for(tree, {support, module, metadata}));
  expect_load_ok(host);
  host.close();

  EXPECT_EQ(probe->reads.load() >= 1, true);
  EXPECT_GE(probe->aborts.load(), 1);
}

TEST(PluginMetadataModuleTest, ScanReadsAllSupportedFormats) {
  TempTree tree;
  auto support = std::make_shared<TestSupportModule>();
  auto metadata = std::make_shared<MetadataModule>();

  tree.add_plugin("demo", "demo", R"LUA(
    local EC = host.enums.error_code
    local function check_meta(data, format, full_tags, lyrics)
      local reader = host.bytes.reader(data)
      local pending, perr = host.metadata.scan(reader)
      assert(pending ~= nil and perr == nil)
      local meta, err = pending:await()
      assert(meta ~= nil and err == nil, "scan failed: " .. tostring(err and err.code))
      local keys = 0
      for _ in pairs(meta) do keys = keys + 1 end
      assert(keys == 16, "元数据表应固定 16 个字段，实际 " .. keys)
      assert(meta.title == "Test Title")
      assert(meta.artist == "Artist A; Artist B")
      assert(type(meta.artists) == "table" and #meta.artists == 2)
      assert(meta.artists[1] == "Artist A" and meta.artists[2] == "Artist B")
      assert(meta.album == "Test Album")
      assert(type(meta.album_artists) == "table")
      if full_tags then
        assert(#meta.album_artists == 1 and meta.album_artists[1] == "Album Artist")
        assert(meta.disc_no == 2)
      else
        assert(#meta.album_artists == 2 and meta.album_artists[1] == "Artist A")
        assert(meta.disc_no == 1)
      end
      assert(meta.lyrics == lyrics)
      assert(meta.year == 2024)
      assert(meta.genre == "Electronic")
      assert(meta.track_no == 3)
      assert(meta.duration_ms > 0)
      assert(meta.bitrate > 0)
      assert(meta.sample_rate > 0)
      assert(meta.channels > 0)
      assert(meta.format == format)
      assert(meta.size_bytes == #data)
    end
    local F = host.test.fixtures
    -- ffmpeg 把 MP3 的 lyrics 写入 USLT，而既有语义只读
    -- LYRICS/UNSYNCEDLYRICS/LYRIC，因此 MP3 这里为空。
    check_meta(F.mp3, "mp3", true, "")
    check_meta(F.flac, "flac", true, "Line one")
    check_meta(F.m4a, "m4a", true, "Line one")
    check_meta(F.ogg, "ogg", true, "Line one")
    check_meta(F.ogg_opus, "ogg", true, "Line one")
    check_meta(F.wav, "wav", false, "")
  )LUA");

  PluginHost host(options_for(tree, {support, metadata}));
  expect_load_ok(host);
  host.close();
}

TEST(PluginMetadataModuleTest, UntaggedDefaultsAndSeekResetAndUnknownLength) {
  TempTree tree;
  auto support = std::make_shared<TestSupportModule>();
  auto metadata = std::make_shared<MetadataModule>();

  tree.add_plugin("demo", "demo", R"LUA(
    local EC = host.enums.error_code
    local function check_untagged(data, format)
      local meta, err = host.metadata.scan(host.bytes.reader(data)):await()
      assert(meta ~= nil and err == nil)
      assert(meta.title == "")
      assert(meta.artist == "")
      assert(type(meta.artists) == "table" and next(meta.artists) == nil)
      assert(meta.album == "")
      assert(type(meta.album_artists) == "table" and next(meta.album_artists) == nil)
      assert(meta.year == 0)
      assert(meta.genre == "")
      assert(meta.track_no == 0)
      assert(meta.disc_no == 1)
      assert(meta.lyrics == "")
      assert(meta.duration_ms > 0)
      assert(meta.bitrate > 0)
      assert(meta.sample_rate > 0)
      assert(meta.channels > 0)
      assert(meta.format == format)
      assert(meta.size_bytes == #data)
    end
    check_untagged(host.test.fixtures.notags_wav, "wav")
    check_untagged(host.test.fixtures.notags_mp3, "mp3")

    -- 调用前游标不影响扫描，固定从 0 开始
    local data = host.test.fixtures.flac
    local reader = host.bytes.reader(data)
    assert(reader:seek(math.floor(#data / 2)) == true)
    local meta, err = host.metadata.scan(reader):await()
    assert(meta ~= nil and err == nil and meta.format == "flac")
    assert(meta.size_bytes == #data and meta.title == "Test Title")

    -- 自定义 reader 验证 seek 记录：第一次是 Lua 手动 seek，第二次必须是扫描 seek(0)
    local custom = host.test.reader(data)
    assert(custom:seek(1234) == true)
    local custom_meta, custom_err = host.metadata.scan(custom):await()
    assert(custom_meta ~= nil and custom_err == nil)

    -- 未知长度：允许一次 prepare 补齐长度
    local unknown = host.test.reader(data, {
      initial_size = -1,
      prepare_size = #data,
    })
    local unknown_meta, unknown_err = host.metadata.scan(unknown):await()
    assert(unknown_meta ~= nil and unknown_err == nil)
    assert(unknown_meta.format == "flac" and unknown_meta.size_bytes == #data)

    -- 未知长度 prepare 后仍未知：unsupported 且只 prepare 一次、不 drain
    local still_unknown = host.test.reader(data, {initial_size = -1})
    local u_meta, u_err = host.metadata.scan(still_unknown):await()
    assert(u_meta == nil and u_err ~= nil)
    assert(u_err.code == EC.unsupported and u_err.retryable == false)

    -- 未知长度 prepare 失败：映射底层错误
    local fail_prepare = host.test.reader(data, {
      initial_size = -1,
      prepare_fails = true,
      prepare_fail_code = "provider_unavailable",
      prepare_fail_retryable = true,
    })
    local f_meta, f_err = host.metadata.scan(fail_prepare):await()
    assert(f_meta == nil and f_err ~= nil)
    assert(f_err.code == EC.provider_unavailable and f_err.retryable == true)
  )LUA");

  PluginHost host(options_for(tree, {support, metadata}));
  expect_load_ok(host);

  ASSERT_GE(support->probe_count(), 4u);
  {
    std::lock_guard<std::mutex> lock(support->probe(0)->seek_mutex);
    const auto &positions = support->probe(0)->seek_positions;
    ASSERT_GE(positions.size(), 2u);
    EXPECT_EQ(positions[0], 1234);
    EXPECT_EQ(positions[1], 0);
  }
  EXPECT_GE(support->probe(1)->prepares.load(), 1);
  EXPECT_GE(support->probe(1)->seeks.load(), 1);
  EXPECT_EQ(support->probe(2)->prepares.load(), 1);
  EXPECT_EQ(support->probe(2)->reads.load(), 0);
  EXPECT_EQ(support->probe(2)->seeks.load(), 1);
  EXPECT_EQ(support->probe(3)->prepares.load(), 1);
  host.close();
}

TEST(PluginMetadataModuleTest, ScanRejectsUnsupportedCorruptAndIOErrors) {
  TempTree tree;
  auto support = std::make_shared<TestSupportModule>();
  auto metadata = std::make_shared<MetadataModule>();

  tree.add_plugin("demo", "demo", R"LUA(
    local EC = host.enums.error_code
    local function expect_unsupported(name, data)
      local meta, err = host.metadata.scan(host.bytes.reader(data)):await()
      assert(meta == nil and err ~= nil, name .. " 应失败")
      assert(err.code == EC.unsupported, name .. " code=" .. tostring(err.code))
      assert(err.retryable == false, name .. " 不应可重试")
    end
    local F = host.test.fixtures
    expect_unsupported("empty", "")
    expect_unsupported("garbage", "definitely not an audio stream 0123456789")
    expect_unsupported("truncated_mp3", string.sub(F.mp3, 1, 100))
    expect_unsupported("truncated_flac", string.sub(F.flac, 1, 2000))
    expect_unsupported("bad_flac", "fLaC" .. string.rep("\0", 128))
    expect_unsupported("aiff", F.aiff)
    expect_unsupported("video_only", F.video_only)
    expect_unsupported("riff_only", "RIFF" .. string.rep("\0", 4) .. "WAVE")

    local broken = host.test.reader(F.flac, {fail_after = 0})
    local meta, err = host.metadata.scan(broken):await()
    assert(meta == nil and err ~= nil)
    assert(err.code == EC.provider_unavailable and err.retryable == true)
  )LUA");

  PluginHost host(options_for(tree, {support, metadata}));
  expect_load_ok(host);
  host.close();
}

TEST(PluginMetadataModuleTest, ExplicitCancelQuotaAndQueueFull) {
  TempTree tree;
  auto support = std::make_shared<TestSupportModule>();
  auto metadata = std::make_shared<MetadataModule>();

  tree.add_plugin("demo", "demo", R"LUA(
    local EC = host.enums.error_code
    local fixture = host.test.fixtures.flac
    -- 显式取消：worker 阻塞在读取中，取消会 abort 底层流
    local blocking = host.test.reader(fixture, {block = true})
    local pending, perr = host.metadata.scan(blocking)
    assert(pending ~= nil and perr == nil)
    host.test.wait_last_reads(1)
    pending:cancel()
    local meta, err = pending:await()
    assert(meta == nil and err ~= nil)
    assert(err.code == EC.cancelled and err.retryable == false)
    local again, aerr = pending:await()
    assert(again == nil and aerr ~= nil and aerr.code == EC.invalid_request)

    -- 配额满：配置上限为 2，第 3 个 scan 立即进入失败 pending
    local r1 = host.test.reader(fixture, {block = true})
    local s1 = host.metadata.scan(r1)
    assert(s1 ~= nil)
    local s2 = host.metadata.scan(host.bytes.reader(fixture))
    assert(s2 ~= nil)
    local r3 = host.test.reader(fixture)
    local s3 = host.metadata.scan(r3)
    assert(s3 ~= nil)
    local m3, e3 = s3:await()
    assert(m3 == nil and e3 ~= nil)
    assert(e3.code == EC.provider_unavailable and e3.retryable == true)
  )LUA");

  MetadataModule::Options options;
  options.scan_threads = 1;
  options.scan_queue = 8;
  options.max_pending_per_plugin = 2;
  auto module = std::make_shared<MetadataModule>(options);
  PluginHost host(options_for(tree, {support, module}));
  expect_load_ok(host);

  ASSERT_GE(support->probe_count(), 3u);
  EXPECT_GE(support->probe(0)->aborts.load(), 1); // 显式取消
  EXPECT_GE(support->probe(2)->aborts.load(), 1); // 配额拒绝后释放
  host.close();
}

TEST(PluginMetadataModuleTest, QueueFullReturnsRetryablePendingFailure) {
  TempTree tree;
  auto support = std::make_shared<TestSupportModule>();
  auto metadata = std::make_shared<MetadataModule>();

  tree.add_plugin("demo", "demo", R"LUA(
    local EC = host.enums.error_code
    local fixture = host.test.fixtures.flac
    local r1 = host.test.reader(fixture, {block = true})
    local s1 = host.metadata.scan(r1)
    assert(s1 ~= nil)
    host.test.wait_last_reads(1)
    local s2 = host.metadata.scan(host.bytes.reader(fixture))
    assert(s2 ~= nil)
    local r3 = host.test.reader(fixture)
    local s3 = host.metadata.scan(r3)
    assert(s3 ~= nil)
    local m3, e3 = s3:await()
    assert(m3 == nil and e3 ~= nil)
    assert(e3.code == EC.provider_unavailable and e3.retryable == true)
  )LUA");

  MetadataModule::Options options;
  options.scan_threads = 1;
  options.scan_queue = 1;
  options.max_pending_per_plugin = 16;
  auto module = std::make_shared<MetadataModule>(options);
  PluginHost host(options_for(tree, {support, module}));
  expect_load_ok(host);

  ASSERT_GE(support->probe_count(), 2u);
  EXPECT_EQ(support->probe(1)->aborts.load(), 1);
  host.close();
  EXPECT_GE(support->probe(0)->aborts.load(), 1);
}

TEST(PluginMetadataModuleTest, CancelQueuedScanAbortsReaderWithoutReading) {
  TempTree tree;
  auto support = std::make_shared<TestSupportModule>();
  auto metadata = std::make_shared<MetadataModule>();

  tree.add_plugin("demo", "demo", R"LUA(
    local EC = host.enums.error_code
    local fixture = host.test.fixtures.flac
    local r1 = host.test.reader(fixture, {block = true})
    local s1 = host.metadata.scan(r1)
    assert(s1 ~= nil)
    host.test.wait_last_reads(1)
    local r2 = host.test.reader(fixture)
    local s2 = host.metadata.scan(r2)
    assert(s2 ~= nil)
    s2:cancel()
    local m2, e2 = s2:await()
    assert(m2 == nil and e2 ~= nil and e2.code == EC.cancelled)
    s1:cancel()
    local m1, e1 = s1:await()
    assert(m1 == nil and e1 ~= nil and e1.code == EC.cancelled)
  )LUA");

  MetadataModule::Options options;
  options.scan_threads = 1;
  options.scan_queue = 4;
  auto module = std::make_shared<MetadataModule>(options);
  PluginHost host(options_for(tree, {support, module}));
  expect_load_ok(host);

  ASSERT_GE(support->probe_count(), 2u);
  EXPECT_GE(support->probe(0)->aborts.load(), 1);
  EXPECT_GE(support->probe(1)->aborts.load(), 1);
  EXPECT_EQ(support->probe(1)->reads.load(), 0);
  EXPECT_EQ(support->probe(1)->seeks.load(), 0);
  host.close();
}

TEST(PluginMetadataModuleTest, PluginCloseCancelsBlockingScanAndSetupReturnCancels) {
  TempTree tree;
  auto support = std::make_shared<TestSupportModule>();
  auto metadata = std::make_shared<MetadataModule>();
  auto driver = std::make_shared<DriverModule>();
  auto inspect = std::make_shared<InspectModule>();

  tree.add_source("demo", "demo", R"LUA(
function wait_scan_close()
  local reader = saved_host.test.reader(saved_host.test.fixtures.flac, {block = true})
  local pending = saved_host.metadata.scan(reader)
  local meta, err = pending:await()
  return "done"
end

function setup(host, settings)
  saved_host = host
  saved_pending = host.metadata.scan(
    host.test.reader(host.test.fixtures.flac, {block = true}))
end

function close()
  local meta, err = saved_pending:await()
  if meta == nil and err ~= nil and err.code == saved_host.enums.error_code.cancelled then
    close_status = "ok"
  else
    close_status = "unexpected:" .. tostring(err and err.code)
  end
end
)LUA");

  PluginHost host(options_for(tree, {support, metadata, driver, inspect}));
  expect_load_ok(host);
  // setup 返回后未等待的 pending 已被协程清理取消并 abort
  auto first = support->probe(0);
  ASSERT_TRUE(first != nullptr);
  EXPECT_TRUE(first->aborted.load());
  EXPECT_GE(first->aborts.load(), 1);

  auto executor = driver->executor_for("demo");
  ASSERT_TRUE(executor != nullptr);
  LuaCallOutcome outcome;
  std::thread worker([&] { outcome = call_function(executor, "wait_scan_close"); });
  ASSERT_TRUE(support->wait_last_reads(1, 1));
  host.close();
  worker.join();

  EXPECT_EQ(outcome.status, LuaCallStatus::Stopped);
  EXPECT_EQ(inspect->get_close_status(), "ok");
  auto second = support->probe(1);
  ASSERT_TRUE(second != nullptr);
  EXPECT_TRUE(second->aborted.load());
  EXPECT_GE(second->aborts.load(), 1);
}

} // namespace
