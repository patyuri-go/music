#ifndef PLUGIN_MEDIA_LUA_DOMAIN_CONVERT_H
#define PLUGIN_MEDIA_LUA_DOMAIN_CONVERT_H

// Lua 表 ↔ 媒体库领域类型的内部共享转换，供 catalog/playlist 等适配器复用。
// 不对外公开。

#include "media/domain.h"
#include "media/library.h"

#include <sol/sol.hpp>

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace musicd::plugin::lua_domain_convert {

using namespace media_library;

bool fail(std::string &error, std::string message);

bool read_track(const sol::object &value, const std::string &library_id,
                Track &out, std::string &error);
bool read_album(const sol::object &value, const std::string &library_id,
                Album &out, std::string &error);
bool read_artist(const sol::object &value, const std::string &library_id,
                 Artist &out, std::string &error);
bool read_playlist(const sol::object &value, const std::string &library_id,
                   Playlist &out, std::string &error);

template <typename T>
using ItemReader =
    std::function<bool(const sol::object &, T &, std::string &)>;

template <typename T>
bool read_page(const sol::object &value, const char *name,
               const ItemReader<T> &read_item, Page<T> &out,
               std::string &error);

bool read_call_result(sol::state_view lua, int result_count, const char *method,
                      std::optional<Error> &script_error,
                      std::optional<sol::object> &value,
                      std::string &error);

bool read_batch(const sol::object &value, const std::vector<TrackRef> &refs,
                const std::string &library_id, const char *capability,
                std::vector<TrackBatchItem> &out, std::string &error);

sol::table make_ref_table(sol::state_view lua, const SourceRef &ref);
sol::table make_ctx_table(sol::state_view lua, const CallContext &ctx);
sol::table make_page_table(sol::state_view lua, const PageRequest &page);

void invalid_ref(std::string &error, const char *method);
Error stopped_error(const CallContext &ctx);

} // namespace musicd::plugin::lua_domain_convert

#endif // PLUGIN_MEDIA_LUA_DOMAIN_CONVERT_H
