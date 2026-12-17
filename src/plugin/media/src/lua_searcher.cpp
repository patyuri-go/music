#include "plugin/media/lua_searcher.h"

#include "lua_domain_convert.h"

#include <optional>
#include <string>
#include <utility>

namespace musicd::plugin {
namespace {

using namespace media_library;
using namespace lua_domain_convert;

constexpr const char *kCapability = "search";

} // namespace

LuaSearcher::LuaSearcher(std::string library_id,
                         std::shared_ptr<PluginExecutor> executor,
                         LuaLibrary::CallbacksPtr callbacks)
    : library_id_(std::move(library_id)), executor_(std::move(executor)),
      callbacks_(std::move(callbacks)) {}

Error LuaSearcher::annotate(Error error) const {
  error.library_id = library_id_;
  error.capability = kCapability;
  return error;
}

Result<Page<SearchHit>> LuaSearcher::search(const SearchQuery &query,
                                            const CallContext &ctx) {
  if (ctx.stopped()) {
    return Result<Page<SearchHit>>::failure(annotate(ctx.stop_error()));
  }

  Page<SearchHit> result;
  std::optional<Error> script_error;
  std::optional<Error> call_error;
  std::string error;
  const LuaCallStatus status = executor_->call_lua(
      [this, &query, &ctx](sol::state_view lua) -> int {
        if (!callbacks_ || !callbacks_->search.valid()) {
          return -1;
        }
        sol::stack::push(lua, callbacks_->search);
        sol::stack::push(lua,
                          make_search_query_table(lua, library_id_, query));
        sol::stack::push(lua, make_ctx_table(lua, ctx));
        return 2;
      },
      [this, &result, &script_error,
       &call_error](sol::state_view lua, int result_count,
                    std::string &read_error) {
        std::optional<sol::object> value;
        if (!read_call_result(lua, result_count, "search", script_error, value,
                              read_error)) {
          call_error = Error::make(ErrorCode::InvalidRequest, read_error);
          return true;
        }
        if (script_error.has_value()) {
          return true;
        }
        if (!value.has_value() || value->get_type() != sol::type::table) {
          call_error = Error::make(ErrorCode::InvalidRequest,
                                   "search 未返回结果表");
          return true;
        }
        const sol::table table = value->as<sol::table>();
        const sol::object items = table.get<sol::object>("items");
        if (is_nil(items)) {
          call_error = Error::make(ErrorCode::InvalidRequest,
                                   "search.items 是必填字段");
          return true;
        }
        if (items.get_type() != sol::type::table) {
          call_error = Error::make(ErrorCode::InvalidRequest,
                                   "search.items 必须是数组");
          return true;
        }
        if (!read_page<SearchHit>(
                *value, "search",
                [this](const sol::object &item, SearchHit &out,
                       std::string &item_error) {
                  return read_search_hit(item, library_id_, out, item_error);
                },
                result, read_error)) {
          call_error = Error::make(ErrorCode::InvalidRequest, read_error);
          return true;
        }
        return true;
      },
      [&ctx]() { return ctx.stopped(); }, error);

  if (status == LuaCallStatus::Stopped) {
    return Result<Page<SearchHit>>::failure(annotate(stopped_error(ctx)));
  }
  if (status == LuaCallStatus::Error) {
    return Result<Page<SearchHit>>::failure(annotate(Error::make(
        ErrorCode::Internal,
        error.empty() ? "Lua search 调用失败" : error)));
  }
  if (script_error.has_value()) {
    return Result<Page<SearchHit>>::failure(annotate(*script_error));
  }
  if (call_error.has_value()) {
    return Result<Page<SearchHit>>::failure(annotate(*call_error));
  }
  return Result<Page<SearchHit>>::success(std::move(result));
}

} // namespace musicd::plugin
