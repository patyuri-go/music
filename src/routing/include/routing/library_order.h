#ifndef MEDIA_LIBRARY_LIBRARY_ORDER_H
#define MEDIA_LIBRARY_LIBRARY_ORDER_H

#include "media/library_priority.h"
#include "media/registry.h"
#include "routing/entity_link.h"

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace media_library {

// 没有任何数字时的最终兜底顺序。解析器内部使用，不对外暴露配置入口。
class BuiltinOrderSource {
public:
  virtual ~BuiltinOrderSource() = default;
  virtual std::vector<std::string> order() const = 0;
};

// 内建兜底顺序：健康状态 > local 平台 > 注册顺序 > library_id。
std::shared_ptr<BuiltinOrderSource>
make_registry_builtin_order(std::shared_ptr<LibraryRegistry> registry);

// 数字优先级 + registry 健康状态 + 兜底顺序的唯一排序实现。
//
// Router 与 EntityLinkResolver 共用同一实例，保证两处对“同一方面该先问谁”
// 的理解一致。数字相同或未设置时回落到 BuiltinOrderSource。
class LibraryOrderResolver {
public:
  LibraryOrderResolver(std::shared_ptr<LibraryRegistry> registry,
                       std::shared_ptr<LibraryPriorityTable> priorities,
                       std::shared_ptr<BuiltinOrderSource> builtin = nullptr);

  // 某个方面的实时顺序：有数字的按数字升序（同数字按兜底顺序），
  // 未设置的按兜底顺序排在其后。
  std::vector<std::string> order(std::string_view aspect) const;
  std::vector<std::string> order(Aspect aspect) const;

  // search 的分层顺序：每个不同数字一个 tier；未设置库各自独立成 tier，
  // 按兜底顺序排列。所有有数字 tier 排在未设置之前。
  std::vector<std::vector<std::string>> search_tiers() const;

private:
  std::vector<std::string> fallback_order() const;
  LibraryPriorityTable::AspectMap numbers_of(std::string_view aspect) const;

  std::shared_ptr<LibraryRegistry> registry_;
  std::shared_ptr<LibraryPriorityTable> priorities_;
  std::shared_ptr<BuiltinOrderSource> builtin_;
};

std::shared_ptr<LibraryOrderResolver>
make_library_order_resolver(std::shared_ptr<LibraryRegistry> registry,
                            std::shared_ptr<LibraryPriorityTable> priorities);

} // namespace media_library

#endif // MEDIA_LIBRARY_LIBRARY_ORDER_H
