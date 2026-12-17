// LibraryOrderResolver 的数字优先级、同数字与兜底顺序测试。
//
// 只使用内存注册表与优先级表，不读配置、不连数据库、不访问网络。

#include "core/config_store.h"
#include "media/library.h"
#include "media/library_priority.h"
#include "media/registry.h"
#include "routing/library_order.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

namespace {

using media_library::CapabilitySet;
using media_library::HealthState;
using media_library::Library;
using media_library::LibraryIdentity;
using media_library::LibraryPriorityTable;
using media_library::LibraryRegistration;
using media_library::LibraryRegistry;
using media_library::make_library_order_resolver;
using media_library::make_library_registry;
using media_library::PlatformKind;

class FakeLibrary final : public Library {
public:
  explicit FakeLibrary(std::string id) : id_(std::move(id)) {}

  LibraryIdentity identity() const override {
    return LibraryIdentity{id_, id_, "local"};
  }
  CapabilitySet capabilities() const override { return {}; }
  void close() noexcept override {}

private:
  std::string id_;
};

void add(const std::shared_ptr<LibraryRegistry> &registry, const std::string &id,
         PlatformKind platform, HealthState health = HealthState::Ok) {
  auto library = std::make_shared<FakeLibrary>(id);
  LibraryRegistration registration;
  registration.library_id = id;
  registration.display_name = id;
  registration.platform = platform;
  registration.initial_health = health;
  ASSERT_TRUE(registry->add(library, registration).ok()) << id;
}

TEST(LibraryOrderResolverTest, UsesExplicitNumbersAscending) {
  auto registry = make_library_registry();
  add(registry, "local-main", PlatformKind::Local);
  add(registry, "netease-main", PlatformKind::NetEase);
  add(registry, "plugin-a", PlatformKind::Lua);

  auto priorities = std::make_shared<LibraryPriorityTable>();
  priorities->replace_config(
      {{"metadata", {{"plugin-a", 5}, {"netease-main", 10}}}});
  auto order = make_library_order_resolver(registry, priorities);

  EXPECT_EQ(order->order("metadata"),
            std::vector<std::string>({"plugin-a", "netease-main",
                                      "local-main"}));
}

TEST(LibraryOrderResolverTest, SameNumberFallsBackToBuiltinOrder) {
  auto registry = make_library_registry();
  add(registry, "local-main", PlatformKind::Local);
  add(registry, "netease-main", PlatformKind::NetEase);
  add(registry, "plugin-a", PlatformKind::Lua);

  auto priorities = std::make_shared<LibraryPriorityTable>();
  priorities->replace_config(
      {{"metadata",
        {{"local-main", 5}, {"netease-main", 5}, {"plugin-a", 5}}}});
  auto order = make_library_order_resolver(registry, priorities);

  EXPECT_EQ(order->order("metadata"),
            std::vector<std::string>({"local-main", "netease-main",
                                      "plugin-a"}));
}

TEST(LibraryOrderResolverTest, UnsetLibrariesFollowNumberedOnes) {
  auto registry = make_library_registry();
  add(registry, "local-main", PlatformKind::Local);
  add(registry, "netease-main", PlatformKind::NetEase);
  add(registry, "plugin-a", PlatformKind::Lua);

  auto priorities = std::make_shared<LibraryPriorityTable>();
  priorities->replace_config({{"metadata", {{"plugin-a", 1}}}});
  auto order = make_library_order_resolver(registry, priorities);

  EXPECT_EQ(order->order("metadata"),
            std::vector<std::string>({"plugin-a", "local-main",
                                      "netease-main"}));
}

TEST(LibraryOrderResolverTest, NoNumbersUsesHealthThenLocalThenRegistration) {
  auto registry = make_library_registry();
  add(registry, "webdav-main", PlatformKind::WebDav);
  add(registry, "local-main", PlatformKind::Local);
  add(registry, "netease-main", PlatformKind::NetEase,
      HealthState::Unavailable);
  add(registry, "local-b", PlatformKind::Local);

  auto order = make_library_order_resolver(
      registry, std::make_shared<LibraryPriorityTable>());

  EXPECT_EQ(order->order("stream"),
            std::vector<std::string>({"local-main", "local-b", "webdav-main",
                                      "netease-main"}));
}

TEST(LibraryOrderResolverTest, SearchTiersGroupSameNumber) {
  auto registry = make_library_registry();
  add(registry, "local-main", PlatformKind::Local);
  add(registry, "netease-main", PlatformKind::NetEase);
  add(registry, "plugin-a", PlatformKind::Lua);

  auto priorities = std::make_shared<LibraryPriorityTable>();
  priorities->replace_config(
      {{"search", {{"local-main", 10}, {"netease-main", 10},
                   {"plugin-a", 20}}}});
  auto order = make_library_order_resolver(registry, priorities);

  const std::vector<std::vector<std::string>> tiers = order->search_tiers();
  ASSERT_EQ(tiers.size(), 2u);
  EXPECT_EQ(tiers[0], std::vector<std::string>({"local-main", "netease-main"}));
  EXPECT_EQ(tiers[1], std::vector<std::string>({"plugin-a"}));
}

TEST(LibraryOrderResolverTest, SearchUnsetEachGetsOwnTierAfterNumbered) {
  auto registry = make_library_registry();
  add(registry, "local-main", PlatformKind::Local);
  add(registry, "netease-main", PlatformKind::NetEase);
  add(registry, "plugin-a", PlatformKind::Lua);

  auto priorities = std::make_shared<LibraryPriorityTable>();
  priorities->replace_config({{"search", {{"plugin-a", 1}}}});
  auto order = make_library_order_resolver(registry, priorities);

  const std::vector<std::vector<std::string>> tiers = order->search_tiers();
  ASSERT_EQ(tiers.size(), 3u);
  EXPECT_EQ(tiers[0], std::vector<std::string>({"plugin-a"}));
  EXPECT_EQ(tiers[1], std::vector<std::string>({"local-main"}));
  EXPECT_EQ(tiers[2], std::vector<std::string>({"netease-main"}));
}

TEST(LibraryOrderResolverTest, SearchWithoutNumbersUsesFallbackTiers) {
  auto registry = make_library_registry();
  add(registry, "local-main", PlatformKind::Local);
  add(registry, "netease-main", PlatformKind::NetEase);

  auto order = make_library_order_resolver(
      registry, std::make_shared<LibraryPriorityTable>());

  const std::vector<std::vector<std::string>> tiers = order->search_tiers();
  ASSERT_EQ(tiers.size(), 2u);
  EXPECT_EQ(tiers[0], std::vector<std::string>({"local-main"}));
  EXPECT_EQ(tiers[1], std::vector<std::string>({"netease-main"}));
}

TEST(ConfigPriorityRuntimeTest, SuccessfulApplySyncsRuntimeTable) {
  config::Config initial;
  config::LocalLibraryConfig options;
  options.id = "local-main";
  initial.libraries.push_back(
      config::LibraryConfig{"local", "local-main", "本地音乐", true,
                            std::move(options)});

  auto table = std::make_shared<LibraryPriorityTable>();
  table->replace_config(initial.library_priority);
  auto store = config::make_config_store(
      initial, nullptr, [table](const config::Config &next) {
        table->replace_config(next.library_priority);
      });

  ASSERT_TRUE(store.priority
                  ->apply({{"search", {{"local-main", 7}}}})
                  .ok());
  EXPECT_EQ(table->value("search", "local-main"), 7);

  EXPECT_FALSE(store.priority
                   ->apply({{"search", {{"ghost", 1}}}})
                   .ok());
  EXPECT_EQ(table->value("search", "local-main"), 7);
}

TEST(LibraryPriorityTableTest, ConfigAndPluginLayersMerge) {
  LibraryPriorityTable table;
  table.replace_config({{"metadata", {{"local-main", 10}}}});
  table.set_plugin("metadata", "plugin-a", 5);

  EXPECT_EQ(table.value("metadata", "local-main"), 10);
  EXPECT_EQ(table.value("metadata", "plugin-a"), 5);
  EXPECT_FALSE(table.value("lyrics", "local-main").has_value());

  table.remove_plugin("plugin-a");
  EXPECT_FALSE(table.value("metadata", "plugin-a").has_value());
  EXPECT_EQ(table.value("metadata", "local-main"), 10);
}

} // namespace
