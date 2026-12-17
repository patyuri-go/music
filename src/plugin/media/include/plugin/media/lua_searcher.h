#ifndef PLUGIN_MEDIA_LUA_SEARCHER_H
#define PLUGIN_MEDIA_LUA_SEARCHER_H

#include "media/library.h"
#include "plugin/media/lua_library.h"

#include <memory>
#include <string>

namespace musicd::plugin {

class LuaSearcher final : public media_library::Searcher {
public:
  LuaSearcher(std::string library_id, std::shared_ptr<PluginExecutor> executor,
              LuaLibrary::CallbacksPtr callbacks);

  media_library::Result<media_library::Page<media_library::SearchHit>>
  search(const media_library::SearchQuery &query,
         const media_library::CallContext &ctx) override;

private:
  media_library::Error annotate(media_library::Error error) const;

  std::string library_id_;
  std::shared_ptr<PluginExecutor> executor_;
  LuaLibrary::CallbacksPtr callbacks_;
};

} // namespace musicd::plugin

#endif // PLUGIN_MEDIA_LUA_SEARCHER_H
