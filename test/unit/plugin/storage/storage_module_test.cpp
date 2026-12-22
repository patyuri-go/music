// host.storage 模块的单元测试。
//
// 通过真实 PluginHost 加载临时 Lua 插件，验证按实体 ID 打开只读读取流时的
// 参数/句柄校验、异步等待与取消、能力预检、错误映射、配额/队列限制、
// 所有权转移与生命周期清理。

#include "support/storage_metadata_test_support.h"

#include "plugin/metadata/metadata_module.h"
#include "plugin/storage/storage_module.h"

#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace plugin_storage_metadata_test;
using musicd::plugin::MetadataModule;
using musicd::plugin::StorageModule;

// ---------------------------------------------------------------------------
// 默认配置

TEST(PluginStorageModuleTest, DefaultPoolAndQuotaOptions) {
  StorageModule::Options storage;
  EXPECT_EQ(storage.open_threads, 2u);
  EXPECT_EQ(storage.open_queue, 64u);
  EXPECT_EQ(storage.reader_threads, 4u);
  EXPECT_EQ(storage.reader_queue, 64u);
  EXPECT_EQ(storage.max_pending_per_plugin, 32u);
}

// ---------------------------------------------------------------------------
// host.storage.open

TEST(PluginStorageModuleTest, OpenValidatesArgumentsAndMapsErrors) {
  TempTree tree;
  auto support = std::make_shared<TestSupportModule>();
  auto storage = std::make_shared<FakeStorage>();
  auto reader_probe = std::make_shared<ReaderShared>();
  reader_probe->data = "abcdef";
  reader_probe->size.store(6);
  reader_probe->gate = std::make_shared<WaitGate>();
  auto opened_reader = std::make_unique<SeekableTestReader>(reader_probe);

  storage->set_opener(
      [opened_reader = std::shared_ptr<SeekableTestReader>(), reader_probe](
          std::string_view id,
          const OpenOptions &) mutable
          -> musicd::Result<std::unique_ptr<IByteReader>> {
        (void)opened_reader;
        const std::string text(id);
        if (text == kIdOk) {
          auto reader = std::make_unique<SeekableTestReader>(reader_probe);
          return musicd::Result<std::unique_ptr<IByteReader>>::success(
              std::move(reader));
        }
        if (text == kId1) {
          return musicd::Result<std::unique_ptr<IByteReader>>::failure(
              Error::make(ErrorCode::InvalidRequest, "bad entity"));
        }
        if (text == kId2) {
          return musicd::Result<std::unique_ptr<IByteReader>>::failure(
              Error::make(ErrorCode::Unsupported, "unsupported entity"));
        }
        if (text == kId3) {
          Error error =
              Error::make(ErrorCode::ProviderUnavailable, "upstream down");
          error.retryable = true;
          return musicd::Result<std::unique_ptr<IByteReader>>::failure(error);
        }
        if (text == kId4) {
          return musicd::Result<std::unique_ptr<IByteReader>>::failure(
              Error::make(ErrorCode::Timeout, "timeout"));
        }
        if (text == kId5) {
          return musicd::Result<std::unique_ptr<IByteReader>>::failure(
              Error::make(ErrorCode::RateLimited, "limited"));
        }
        if (text == kId6) {
          return musicd::Result<std::unique_ptr<IByteReader>>::failure(
              Error::make(ErrorCode::Internal, "internal"));
        }
        if (text == kId7) {
          return musicd::Result<std::unique_ptr<IByteReader>>::failure(
              Error::make(ErrorCode::Cancelled, "cancelled"));
        }
        return musicd::Result<std::unique_ptr<IByteReader>>::failure(
            Error::make(ErrorCode::Internal, "unknown entity"));
      });
  (void)opened_reader;

  tree.add_plugin("demo", "demo", R"LUA(
    local EC = host.enums.error_code
    local function expect_invalid(...)
      local p, err = host.storage.open(...)
      assert(p == nil, "非法参数不应返回句柄")
      assert(type(err) == "table" and err.code == EC.invalid_request)
      assert(err.retryable == false)
      assert(type(err.message) == "string" and #err.message > 0)
    end
    expect_invalid()
    expect_invalid("00000000-0000-0000-0000-0000000000aa", "extra")
    expect_invalid(123)
    expect_invalid(nil)
    expect_invalid("not-a-uuid")
    expect_invalid("00000000-0000-0000-0000-00000000000z")
    expect_invalid("")
    expect_invalid("   ")

    local function await_error(id)
      local p, open_err = host.storage.open(id)
      assert(p ~= nil and open_err == nil, "合法 UUID 应返回 pending")
      local reader, err = p:await()
      assert(reader == nil and err ~= nil)
      return err
    end
    local e1 = await_error("00000000-0000-0000-0000-000000000001")
    assert(e1.code == EC.invalid_request and e1.retryable == false)
    local e2 = await_error("00000000-0000-0000-0000-000000000002")
    assert(e2.code == EC.unsupported and e2.retryable == false)
    local e3 = await_error("00000000-0000-0000-0000-000000000003")
    assert(e3.code == EC.provider_unavailable and e3.retryable == true)
    local e4 = await_error("00000000-0000-0000-0000-000000000004")
    assert(e4.code == EC.provider_unavailable and e4.retryable == true)
    local e5 = await_error("00000000-0000-0000-0000-000000000005")
    assert(e5.code == EC.provider_unavailable and e5.retryable == true)
    local e6 = await_error("00000000-0000-0000-0000-000000000006")
    assert(e6.code == EC.internal and e6.retryable == false)
    local e7 = await_error("00000000-0000-0000-0000-000000000007")
    assert(e7.code == EC.cancelled and e7.retryable == false)

    local p, err = host.storage.open("  00000000-0000-0000-0000-0000000000aa  ")
    assert(p ~= nil and err == nil)
    local reader, rerr = p:await()
    assert(reader ~= nil and rerr == nil)
    local info = reader:info()
    assert(info.size_bytes == 6 and info.seekable == true)
    assert(reader:close() == true)
  )LUA");

  StorageModule::Options options;
  auto module = std::make_shared<StorageModule>(storage, options);
  PluginHost host(options_for(tree, {support, module}));
  expect_load_ok(host);
  host.close();

  EXPECT_EQ(storage->open_calls(), 8);
  const auto ids = storage->opened_ids();
  ASSERT_EQ(ids.size(), 8u);
  EXPECT_EQ(ids.back(), kIdOk);
  EXPECT_GT(reader_probe->aborts.load(), 0);
}

TEST(PluginStorageModuleTest, OpenReturnsLazyReaderAndTransfersToScan) {
  TempTree tree;
  auto support = std::make_shared<TestSupportModule>();
  auto storage = std::make_shared<FakeStorage>();
  auto probe = std::make_shared<ReaderShared>();
  probe->data = fixture_bytes("sample.flac");
  probe->size.store(static_cast<int64_t>(probe->data.size()));
  probe->gate = std::make_shared<WaitGate>();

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
    local again, aerr = p:await()
    assert(again == nil and aerr ~= nil and aerr.code == EC.invalid_request)
    local info = reader:info()
    assert(info.seekable == true)
    assert(info.size_bytes == #host.test.fixtures.flac)
    assert(reader:seek(0) == true)
    local scan = host.metadata.scan(reader)
    assert(scan ~= nil)
    local meta, serr = scan:await()
    assert(meta ~= nil and serr == nil)
    assert(meta.format == "flac" and meta.title == "Test Title")
    -- 所有权已转移，Lua 句柄失效
    local bad, berr = reader:read(1)
    assert(bad == nil and berr ~= nil and berr.code == EC.invalid_request)
    local bad2, berr2 = host.metadata.scan(reader)
    assert(bad2 == nil and berr2 ~= nil and berr2.code == EC.invalid_request)
  )LUA");

  auto module = std::make_shared<StorageModule>(storage);
  auto metadata = std::make_shared<MetadataModule>();
  PluginHost host(options_for(tree, {support, module, metadata}));
  expect_load_ok(host);
  host.close();

  EXPECT_EQ(storage->open_calls(), 1);
  EXPECT_EQ(storage->opened_ids(), std::vector<std::string>{kIdOk});
  EXPECT_EQ(probe->prepares.load(), 0);
  EXPECT_GT(probe->reads.load(), 0);
  EXPECT_GT(probe->aborts.load(), 0);
}

TEST(PluginStorageModuleTest, ReaderSupportsAsyncReadSeekPrepareAndClose) {
  TempTree tree;
  auto support = std::make_shared<TestSupportModule>();
  auto storage = std::make_shared<FakeStorage>();
  auto probe = std::make_shared<ReaderShared>();
  probe->data = "0123456789";
  probe->size.store(10);
  probe->gate = std::make_shared<WaitGate>();

  storage->set_opener(
      [probe](std::string_view, const OpenOptions &)
          -> musicd::Result<std::unique_ptr<IByteReader>> {
        return musicd::Result<std::unique_ptr<IByteReader>>::success(
            std::make_unique<SeekableTestReader>(probe));
      });

  tree.add_plugin("demo", "demo", R"LUA(
    local p = host.storage.open("00000000-0000-0000-0000-0000000000aa")
    local reader, err = p:await()
    assert(reader ~= nil and err == nil)
    assert(reader:prepare() == true)
    local first, e1 = reader:read(4):await()
    assert(first == "0123" and e1 == nil)
    local second, e2 = reader:read(100):await()
    assert(second == "456789" and e2 == nil)
    local third, e3 = reader:read(4):await()
    assert(third == "" and e3 == nil)
    assert(reader:seek(2) == true)
    local fourth, e4 = reader:read(3):await()
    assert(fourth == "234" and e4 == nil)
    assert(reader:close() == true)
    local closed, cerr = reader:read(1)
    assert(closed == nil and cerr ~= nil and cerr.code == host.enums.error_code.cancelled)
  )LUA");

  auto module = std::make_shared<StorageModule>(storage);
  PluginHost host(options_for(tree, {support, module}));
  expect_load_ok(host);
  host.close();

  EXPECT_EQ(probe->prepares.load(), 1);
  EXPECT_GT(probe->reads.load(), 0);
  EXPECT_GE(probe->seeks.load(), 1);
  EXPECT_GT(probe->aborts.load(), 0);
}

TEST(PluginStorageModuleTest, ReaderMapsUpstreamErrorsToProviderUnavailable) {
  TempTree tree;
  auto support = std::make_shared<TestSupportModule>();
  auto storage = std::make_shared<FakeStorage>();
  auto read_fail = std::make_shared<ReaderShared>();
  read_fail->data = "abcdef";
  read_fail->size.store(6);
  read_fail->gate = std::make_shared<WaitGate>();
  read_fail->fail_after = 0;
  auto prepare_fail = std::make_shared<ReaderShared>();
  prepare_fail->data = "abcdef";
  prepare_fail->size.store(6);
  prepare_fail->gate = read_fail->gate;
  prepare_fail->prepare_fails = true;
  prepare_fail->prepare_fail_code = "rate_limited";
  prepare_fail->prepare_fail_retryable = false;

  storage->set_opener(
      [read_fail, prepare_fail](std::string_view id, const OpenOptions &)
          -> musicd::Result<std::unique_ptr<IByteReader>> {
        auto reader = std::string(id) == kIdOk
                          ? std::make_unique<SeekableTestReader>(read_fail)
                          : std::make_unique<SeekableTestReader>(prepare_fail);
        return musicd::Result<std::unique_ptr<IByteReader>>::success(
            std::move(reader));
      });

  tree.add_plugin("demo", "demo", R"LUA(
    local EC = host.enums.error_code
    local p1 = host.storage.open("00000000-0000-0000-0000-0000000000aa")
    local r1, oe1 = p1:await()
    assert(r1 ~= nil and oe1 == nil)
    local data, err = r1:read(4):await()
    assert(data == nil and err ~= nil)
    assert(err.code == EC.provider_unavailable and err.retryable == true)

    local p2 = host.storage.open("00000000-0000-0000-0000-000000000001")
    local r2, oe2 = p2:await()
    assert(r2 ~= nil and oe2 == nil)
    local ok, perr = r2:prepare()
    assert(ok == nil and perr ~= nil)
    assert(perr.code == EC.provider_unavailable and perr.retryable == true)
  )LUA");

  auto module = std::make_shared<StorageModule>(storage);
  PluginHost host(options_for(tree, {support, module}));
  expect_load_ok(host);
  host.close();

  EXPECT_GE(read_fail->reads.load(), 1);
  EXPECT_GE(prepare_fail->prepares.load(), 1);
  EXPECT_GE(read_fail->aborts.load(), 1);
  EXPECT_GE(prepare_fail->aborts.load(), 1);
}

TEST(PluginStorageModuleTest, ReaderReadPoolFullReturnsRetryableUnavailable) {
  TempTree tree;
  auto support = std::make_shared<TestSupportModule>();
  auto storage = std::make_shared<FakeStorage>();
  std::vector<std::shared_ptr<ReaderShared>> probes;
  for (int i = 0; i < 3; ++i) {
    auto probe = std::make_shared<ReaderShared>();
    probe->data = "abcdef";
    probe->size.store(6);
    probe->gate = std::make_shared<WaitGate>();
    probe->block_reads = true;
    probes.push_back(probe);
    support->register_probe(probe);
  }
  for (int i = 1; i < 3; ++i) {
    probes[i]->gate = probes[0]->gate;
  }

  storage->set_opener(
      [probes](std::string_view id, const OpenOptions &)
          -> musicd::Result<std::unique_ptr<IByteReader>> {
        std::size_t index = 0;
        if (id == kId1) {
          index = 1;
        } else if (id == kId2) {
          index = 2;
        }
        return musicd::Result<std::unique_ptr<IByteReader>>::success(
            std::make_unique<SeekableTestReader>(probes[index]));
      });

  tree.add_plugin("demo", "demo", R"LUA(
    local EC = host.enums.error_code
    local function open(id)
      local p = host.storage.open(id)
      assert(p ~= nil)
      local r, err = p:await()
      assert(r ~= nil and err == nil)
      return r
    end
    local r1 = open("00000000-0000-0000-0000-0000000000aa")
    local r2 = open("00000000-0000-0000-0000-000000000001")
    local r3 = open("00000000-0000-0000-0000-000000000002")
    local op1 = r1:read(1)
    assert(op1 ~= nil)
    host.test.wait_probe_reads(0, 1)
    local op2, oerr2 = r2:read(1)
    assert(op2 ~= nil, tostring(oerr2 and oerr2.code) .. ":" .. tostring(oerr2 and oerr2.message))
    local blocked, err = r3:read(1)
    assert(blocked == nil and err ~= nil)
    assert(err.code == EC.provider_unavailable and err.retryable == true)
    host.test.release_reads()
    local d1, e1 = op1:await()
    assert(type(d1) == "string" and #d1 == 1 and e1 == nil)
    local d2, e2 = op2:await()
    assert(type(d2) == "string" and #d2 == 1 and e2 == nil)
  )LUA");

  StorageModule::Options options;
  options.reader_threads = 1;
  options.reader_queue = 1;
  auto module = std::make_shared<StorageModule>(storage, options);
  PluginHost host(options_for(tree, {support, module}));
  expect_load_ok(host);
  host.close();

  EXPECT_GE(probes[0]->reads.load(), 1);
  EXPECT_GE(probes[1]->reads.load(), 1);
  EXPECT_EQ(probes[2]->reads.load(), 0);
  EXPECT_GE(probes[2]->aborts.load(), 1);
}

TEST(PluginStorageModuleTest, OpenRejectsNonSeekableStreamsAndAborts) {
  TempTree tree;
  auto support = std::make_shared<TestSupportModule>();
  auto storage = std::make_shared<FakeStorage>();
  auto plain = std::make_shared<ReaderShared>();
  plain->data = "plain";
  plain->size.store(5);
  plain->gate = std::make_shared<WaitGate>();
  auto meta_only = std::make_shared<ReaderShared>();
  meta_only->data = "meta";
  meta_only->size.store(4);
  meta_only->gate = plain->gate;
  auto non_seekable = std::make_shared<ReaderShared>();
  non_seekable->data = "noseek";
  non_seekable->size.store(6);
  non_seekable->info_seekable = false;
  non_seekable->gate = plain->gate;

  storage->set_opener(
      [plain, meta_only, non_seekable](std::string_view id,
                                       const OpenOptions &)
          -> musicd::Result<std::unique_ptr<IByteReader>> {
        const std::string text(id);
        if (text == kIdOk) {
          auto reader = std::make_unique<PlainTestReader>(plain);
          return musicd::Result<std::unique_ptr<IByteReader>>::success(
              std::move(reader));
        }
        if (text == kId1) {
          auto reader = std::make_unique<MetaOnlyTestReader>(meta_only);
          return musicd::Result<std::unique_ptr<IByteReader>>::success(
              std::move(reader));
        }
        auto reader = std::make_unique<SeekableTestReader>(non_seekable);
        return musicd::Result<std::unique_ptr<IByteReader>>::success(
            std::move(reader));
      });

  tree.add_plugin("demo", "demo", R"LUA(
    local EC = host.enums.error_code
    local function check(id)
      local p = host.storage.open(id)
      assert(p ~= nil)
      local reader, err = p:await()
      assert(reader == nil and err ~= nil)
      assert(err.code == EC.unsupported and err.retryable == false)
    end
    check("00000000-0000-0000-0000-0000000000aa")
    check("00000000-0000-0000-0000-000000000001")
    check("00000000-0000-0000-0000-000000000002")
  )LUA");

  auto module = std::make_shared<StorageModule>(storage);
  PluginHost host(options_for(tree, {support, module}));
  expect_load_ok(host);
  EXPECT_EQ(plain->aborts.load(), 1);
  EXPECT_EQ(meta_only->aborts.load(), 1);
  EXPECT_EQ(non_seekable->aborts.load(), 1);
  EXPECT_EQ(plain->reads.load(), 0);
  EXPECT_EQ(plain->prepares.load(), 0);
  host.close();
}

TEST(PluginStorageModuleTest, ExplicitCancelAndQuotaAndQueueFull) {
  TempTree tree;
  auto support = std::make_shared<TestSupportModule>();
  auto storage = std::make_shared<FakeStorage>();
  storage->set_block_open(true);

  tree.add_plugin("demo", "demo", R"LUA(
    local EC = host.enums.error_code
    -- 队列满：1 个运行 + 1 个排队，第 3 个提交失败
    local p1 = host.storage.open("00000000-0000-0000-0000-000000000001")
    assert(p1 ~= nil)
    host.test.wait()
    local p2 = host.storage.open("00000000-0000-0000-0000-000000000002")
    assert(p2 ~= nil)
    local p3 = host.storage.open("00000000-0000-0000-0000-000000000003")
    assert(p3 ~= nil)
    local r3, e3 = p3:await()
    assert(r3 == nil and e3 ~= nil)
    assert(e3.code == EC.provider_unavailable and e3.retryable == true)

    -- 显式取消运行中的请求
    p1:cancel()
    local r1, err1 = p1:await()
    assert(r1 == nil and err1 ~= nil and err1.code == EC.cancelled)
    assert(err1.retryable == false)
    local again, again_err = p1:await()
    assert(again == nil and again_err ~= nil and again_err.code == EC.invalid_request)
    p2:cancel()
    local r2, err2 = p2:await()
    assert(r2 == nil and err2 ~= nil and err2.code == EC.cancelled)
  )LUA");

  StorageModule::Options options;
  options.open_threads = 1;
  options.open_queue = 1;
  options.max_pending_per_plugin = 32;
  auto module = std::make_shared<StorageModule>(storage, options);
  support->set_wait_fn([storage] { storage->wait_started(1); });
  PluginHost host(options_for(tree, {support, module}));
  expect_load_ok(host);
  host.close();

  EXPECT_GE(storage->cancelled_observed(), 1);
  EXPECT_LE(storage->started(), 2);
}

TEST(PluginStorageModuleTest, QuotaFullReturnsRetryablePendingFailure) {
  TempTree tree;
  auto support = std::make_shared<TestSupportModule>();
  auto storage = std::make_shared<FakeStorage>();
  storage->set_block_open(true);

  tree.add_plugin("demo", "demo", R"LUA(
    local EC = host.enums.error_code
    local p1 = host.storage.open("00000000-0000-0000-0000-000000000001")
    assert(p1 ~= nil)
    host.test.wait()
    local p2 = host.storage.open("00000000-0000-0000-0000-000000000002")
    assert(p2 ~= nil)
    local p3 = host.storage.open("00000000-0000-0000-0000-000000000003")
    assert(p3 ~= nil)
    local r3, err3 = p3:await()
    assert(r3 == nil and err3 ~= nil)
    assert(err3.code == EC.provider_unavailable and err3.retryable == true)
  )LUA");

  StorageModule::Options options;
  options.open_threads = 1;
  options.open_queue = 8;
  options.max_pending_per_plugin = 2;
  auto module = std::make_shared<StorageModule>(storage, options);
  support->set_wait_fn([storage] { storage->wait_started(1); });
  PluginHost host(options_for(tree, {support, module}));
  expect_load_ok(host);
  host.close();
  EXPECT_GE(storage->cancelled_observed(), 1);
}

TEST(PluginStorageModuleTest, PluginCloseCancelsBlockingOpen) {
  TempTree tree;
  auto support = std::make_shared<TestSupportModule>();
  auto storage = std::make_shared<FakeStorage>();
  storage->set_block_open(true);
  auto driver = std::make_shared<DriverModule>();

  tree.add_source("demo", "demo", R"LUA(
function start_wait_open()
  local p = saved_host.storage.open("00000000-0000-0000-0000-0000000000aa")
  assert(p ~= nil)
  local reader, err = p:await()
  return "done"
end

function setup(host, settings)
  saved_host = host
end
)LUA");

  auto module = std::make_shared<StorageModule>(storage);
  PluginHost host(options_for(tree, {support, module, driver}));
  expect_load_ok(host);
  auto executor = driver->executor_for("demo");
  ASSERT_TRUE(executor != nullptr);

  LuaCallOutcome outcome;
  std::thread worker([&] { outcome = call_function(executor, "start_wait_open"); });
  ASSERT_TRUE(storage->wait_started(1));
  host.close();
  worker.join();

  EXPECT_EQ(outcome.status, LuaCallStatus::Stopped);
  EXPECT_GE(storage->cancelled_observed(), 1);
}

TEST(PluginStorageModuleTest, SetupReturnCancelsUnawaitedOpenAndAbortsReader) {
  TempTree tree;
  auto support = std::make_shared<TestSupportModule>();
  auto storage = std::make_shared<FakeStorage>();
  auto probe = std::make_shared<ReaderShared>();
  probe->data = fixture_bytes("sample.flac");
  probe->size.store(static_cast<int64_t>(probe->data.size()));
  probe->gate = std::make_shared<WaitGate>();

  storage->set_opener(
      [probe](std::string_view, const OpenOptions &)
          -> musicd::Result<std::unique_ptr<IByteReader>> {
        return musicd::Result<std::unique_ptr<IByteReader>>::success(
            std::make_unique<SeekableTestReader>(probe));
      });
  auto inspect = std::make_shared<InspectModule>();

  tree.add_source("demo", "demo", R"LUA(
function setup(host, settings)
  saved_host = host
  saved_open = host.storage.open("00000000-0000-0000-0000-0000000000aa")
  assert(saved_open ~= nil)
  -- 让 open worker 在 setup 返回前完成，随后由协程清理中止已就绪的读取流。
  host.test.sleep_ms(50)
end

function close()
  local reader, err = saved_open:await()
  if reader == nil and err ~= nil and
     err.code == saved_host.enums.error_code.cancelled then
    close_status = "ok"
  else
    close_status = "unexpected"
  end
end
)LUA");

  auto module = std::make_shared<StorageModule>(storage);
  PluginHost host(options_for(tree, {support, module, inspect}));
  expect_load_ok(host);

  for (int i = 0; i < 5000 && probe->aborts.load() == 0; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  EXPECT_GE(probe->aborts.load(), 1);
  host.close();
  EXPECT_EQ(inspect->get_close_status(), "ok");
  EXPECT_GE(probe->aborts.load(), 1);
}

} // namespace
