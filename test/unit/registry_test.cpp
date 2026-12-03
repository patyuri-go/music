// 注册表（media_library::LibraryRegistry）的纯单元测试。
//
// 只覆盖注册表的对外契约：注册校验、所有权、按 id 查询与借用（acquire）。
// 不读 config.json、不连数据库、不访问网络；库实例全部用下方的 FakeLibrary。

#include "media_library/error.h"
#include "media_library/library.h"
#include "runtime/registry.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using media_library::CapabilityId;
using media_library::CapabilitySet;
using media_library::CapabilityState;
using media_library::ErrorCode;
using media_library::Library;
using media_library::LibraryIdentity;
using media_library::LibraryRegistration;
using media_library::LibraryRegistry;
using media_library::make_library_registry;
using media_library::PlatformKind;
using media_library::Status;

// 最小假实现：注册表只用到 identity() / capabilities() / close()。
class FakeLibrary final : public Library {
public:
  explicit FakeLibrary(std::string id,
                       std::vector<CapabilityId> supported = {}) : id_(std::move(id)) {
    for (const CapabilityId capability : supported) {
      CapabilityState state;
      state.id = capability;
      state.supported = true;
      state.available = true;
      caps_.items.push_back(state);
    }
  }

  LibraryIdentity identity() const override {
    return LibraryIdentity{id_, id_, "local"};
  }
  CapabilitySet capabilities() const override { return caps_; }
  void close() noexcept override { ++close_calls; }

  int close_calls = 0;

private:
  std::string id_;
  CapabilitySet caps_;
};

// 包一层是为了让调用点能直接写 {CapabilityId::X}：
// braced-init-list 无法穿过 make_shared 的参数推导。
std::shared_ptr<FakeLibrary>
makeFakeLibrary(const std::string &library_id,
                std::vector<CapabilityId> supported = {}) {
  return std::make_shared<FakeLibrary>(library_id, std::move(supported));
}

LibraryRegistration registrationFor(const std::string &library_id) {
  LibraryRegistration registration;
  registration.library_id = library_id;
  registration.display_name = library_id;
  return registration;
}

// ---- 注册与查询 -----------------------------------------------------------

// 注册成功后 find() 能取回完整注册项。
TEST(RegistryTest, AddThenFindReturnsRegistration) {
  const auto registry = make_library_registry();
  auto library = makeFakeLibrary("lib-a", {CapabilityId::CatalogRead});

  LibraryRegistration registration = registrationFor("lib-a");
  registration.display_name = "Library A";
  registration.platform = PlatformKind::WebDav;
  registration.priority = 7;
  registration.enabled = false;
  ASSERT_TRUE(registry->add(library, registration).ok());

  const auto found = registry->find("lib-a");
  ASSERT_TRUE(found.has_value());
  EXPECT_EQ(found->library_id, "lib-a");
  EXPECT_EQ(found->display_name, "Library A");
  EXPECT_EQ(found->platform, PlatformKind::WebDav);
  EXPECT_EQ(found->priority, 7);
  EXPECT_FALSE(found->enabled);
}

// capabilities() 反映的是库自己声明的能力，而不是注册项里的字段。
TEST(RegistryTest, CapabilitiesReflectLibraryDeclaration) {
  const auto registry = make_library_registry();
  auto library = makeFakeLibrary(
      "lib-a", {CapabilityId::CatalogRead, CapabilityId::LyricsRead});
  ASSERT_TRUE(registry->add(library, registrationFor("lib-a")).ok());

  const auto capabilities = registry->capabilities("lib-a");
  ASSERT_TRUE(capabilities.has_value());
  EXPECT_TRUE(capabilities->supports(CapabilityId::CatalogRead));
  EXPECT_TRUE(capabilities->available(CapabilityId::CatalogRead));
  EXPECT_TRUE(capabilities->supports(CapabilityId::LyricsRead));
  // 未声明的能力不应出现，也不应被误报为支持。
  EXPECT_FALSE(capabilities->supports(CapabilityId::Search));
}

// 同一个 library_id 注册两次返回 Conflict，第二次不能覆盖第一次的实例。
TEST(RegistryTest, DuplicateLibraryIdReturnsConflict) {
  const auto registry = make_library_registry();
  auto first = makeFakeLibrary("lib-a", {CapabilityId::CatalogRead});
  auto second = makeFakeLibrary("lib-a", {CapabilityId::Search});
  ASSERT_TRUE(registry->add(first, registrationFor("lib-a")).ok());

  const Status duplicate = registry->add(second, registrationFor("lib-a"));
  ASSERT_FALSE(duplicate.ok());
  EXPECT_EQ(duplicate.error().code, ErrorCode::Conflict);

  // 原注册项仍在，且能力仍来自第一个实例。
  const auto capabilities = registry->capabilities("lib-a");
  ASSERT_TRUE(capabilities.has_value());
  EXPECT_TRUE(capabilities->supports(CapabilityId::CatalogRead));
  EXPECT_FALSE(capabilities->supports(CapabilityId::Search));
}

// null 库直接被拒绝。
TEST(RegistryTest, NullLibraryIsInvalidRequest) {
  const auto registry = make_library_registry();
  const Status status = registry->add(nullptr, registrationFor("lib-a"));
  ASSERT_FALSE(status.ok());
  EXPECT_EQ(status.error().code, ErrorCode::InvalidRequest);
}

// 空 library_id 直接被拒绝。
TEST(RegistryTest, EmptyLibraryIdIsInvalidRequest) {
  const auto registry = make_library_registry();
  auto library = makeFakeLibrary("lib-a", {CapabilityId::CatalogRead});
  const Status status = registry->add(library, registrationFor(""));
  ASSERT_FALSE(status.ok());
  EXPECT_EQ(status.error().code, ErrorCode::InvalidRequest);
  EXPECT_FALSE(registry->find("").has_value());
}

// 注册项 id 与库自身 identity 不一致时拒绝注册。
TEST(RegistryTest, IdentityMismatchIsInvalidRequest) {
  const auto registry = make_library_registry();
  auto library = makeFakeLibrary("lib-a", {CapabilityId::CatalogRead});
  const Status status = registry->add(library, registrationFor("lib-b"));
  ASSERT_FALSE(status.ok());
  EXPECT_EQ(status.error().code, ErrorCode::InvalidRequest);
  EXPECT_FALSE(registry->find("lib-b").has_value());
  EXPECT_FALSE(registry->find("lib-a").has_value());
}

// ---- 所有权 ---------------------------------------------------------------

// 外部只留 weak_ptr：registry 存活期间库实例被接管，remove 后引用计数归零。
TEST(RegistryTest, RegistryOwnsLibraryUntilRemoved) {
  const auto registry = make_library_registry();
  auto library = makeFakeLibrary("lib-a", {CapabilityId::CatalogRead});
  std::weak_ptr<Library> weak = library;

  ASSERT_TRUE(registry->add(library, registrationFor("lib-a")).ok());
  // 交出最后一个外部强引用，此后唯一持有者应是 registry。
  library.reset();
  {
    const auto locked = weak.lock();
    ASSERT_NE(locked, nullptr);
    EXPECT_EQ(locked->identity().library_id, "lib-a");
  }

  ASSERT_TRUE(registry->remove("lib-a").ok());
  EXPECT_TRUE(weak.expired());
  EXPECT_FALSE(registry->find("lib-a").has_value());
}

// ---- 借用（acquire） -------------------------------------------------------

// 未知 id 不能借到实例。
TEST(RegistryTest, AcquireUnknownIdIsInvalidRequest) {
  const auto registry = make_library_registry();
  const auto result =
      registry->acquire("missing", CapabilityId::CatalogRead, 0, media_library::CallContext{});
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, ErrorCode::InvalidRequest);
  EXPECT_EQ(result.error().library_id, "missing");
}

// 空 id 不能借到实例。
TEST(RegistryTest, AcquireEmptyIdIsInvalidRequest) {
  const auto registry = make_library_registry();
  const auto result =
      registry->acquire("", CapabilityId::CatalogRead, 0, media_library::CallContext{});
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, ErrorCode::InvalidRequest);
}

// remove 之后 lease 仍然持有实例：租约的强引用与注册表的所有权相互独立。
TEST(RegistryTest, LeaseSurvivesRemove) {
  const auto registry = make_library_registry();
  auto library = makeFakeLibrary("lib-a", {CapabilityId::CatalogRead});
  ASSERT_TRUE(registry->add(library, registrationFor("lib-a")).ok());

  auto lease = registry->acquire("lib-a", CapabilityId::CatalogRead, 0, media_library::CallContext{});
  ASSERT_TRUE(lease.ok());
  EXPECT_TRUE(lease.value().holds());
  ASSERT_NE(lease.value().library(), nullptr);

  ASSERT_TRUE(registry->remove("lib-a").ok());
  EXPECT_EQ(library->close_calls, 1);

  // 租约未被 remove 打断：holds() 仍为真，library() 仍指向同一个可用实例。
  EXPECT_TRUE(lease.value().holds());
  ASSERT_NE(lease.value().library(), nullptr);
  EXPECT_EQ(lease.value().library()->identity().library_id, "lib-a");

  lease.value().finish(std::nullopt);
  EXPECT_FALSE(lease.value().holds());
}

// finish() 幂等：第二次调用不崩溃，也不会重复归还并发名额。
TEST(RegistryTest, LeaseFinishIsIdempotent) {
  const auto registry = make_library_registry();
  auto library = makeFakeLibrary("lib-a", {CapabilityId::CatalogRead});
  LibraryRegistration registration = registrationFor("lib-a");
  registration.limits.max_concurrency = 2;
  ASSERT_TRUE(registry->add(library, registration).ok());

  auto lease_a = registry->acquire("lib-a", CapabilityId::CatalogRead, 0, media_library::CallContext{});
  ASSERT_TRUE(lease_a.ok());
  auto lease_b = registry->acquire("lib-a", CapabilityId::CatalogRead, 0, media_library::CallContext{});
  ASSERT_TRUE(lease_b.ok()); // 两个名额都已占用

  // 第一次 finish 归还一个名额；第二次必须是 no-op。
  lease_a.value().finish(std::nullopt);
  EXPECT_FALSE(lease_a.value().holds());
  lease_a.value().finish(std::nullopt);
  EXPECT_FALSE(lease_a.value().holds());

  // 只归还了一个名额，所以还能再借到一个。
  auto lease_c = registry->acquire("lib-a", CapabilityId::CatalogRead, 0, media_library::CallContext{});
  ASSERT_TRUE(lease_c.ok());

  // 名额此时已满；给一个已经过去的 deadline，应立即超时。
  // 若第二次 finish 重复归还，这里会错误地借到名额。
  media_library::CallContext expired;
  expired.cancel =
      std::make_shared<media_library::RequestCancel>(std::int64_t{0});
  const auto blocked =
      registry->acquire("lib-a", CapabilityId::CatalogRead, 0, expired);
  ASSERT_FALSE(blocked.ok());
  EXPECT_EQ(blocked.error().code, ErrorCode::Timeout);
}

// ---- 注销 -----------------------------------------------------------------

// 移除不存在的 id 返回 NotFound。
TEST(RegistryTest, RemoveUnknownIdReturnsNotFound) {
  const auto registry = make_library_registry();
  const Status status = registry->remove("missing");
  ASSERT_FALSE(status.ok());
  EXPECT_EQ(status.error().code, ErrorCode::NotFound);
}

} // namespace