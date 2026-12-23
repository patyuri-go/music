cmake_minimum_required(VERSION 3.23)
project(musicd)

enable_testing()

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_CXX_STANDARD 17)

# 构建类型由 preset / 命令行决定；只有完全没指定时才回退 Release。
# 不要无条件 set(CMAKE_BUILD_TYPE ...)，那会遮蔽 preset 里的缓存变量。
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "构建类型" FORCE)
endif()

# ---------------------------------------------------------------------------
# 产物布局：生产二进制进 build/bin，测试相关可执行文件进 build/bin/test。
# ---------------------------------------------------------------------------
set(MUSICD_BIN_DIR "${CMAKE_BINARY_DIR}/bin")
set(MUSICD_TEST_BIN_DIR "${MUSICD_BIN_DIR}/test")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${MUSICD_BIN_DIR}")

function(musicd_test_target target)
  set_target_properties(${target} PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${MUSICD_TEST_BIN_DIR}"
  )
endfunction()

# ---------------------------------------------------------------------------
# vcpkg manifest 模式
# ---------------------------------------------------------------------------
if(NOT DEFINED ENV{VCPKG_ROOT})
  message(FATAL_ERROR "未设置 VCPKG_ROOT（例如 export VCPKG_ROOT=/opt/vcpkg）")
endif()
set(MUSICD_VCPKG_ROOT "$ENV{VCPKG_ROOT}")

if(NOT EXISTS "${MUSICD_VCPKG_ROOT}/vcpkg")
  message(FATAL_ERROR "VCPKG_ROOT=${MUSICD_VCPKG_ROOT} 下找不到 vcpkg 可执行文件")
endif()

set(MUSICD_VCPKG_BASELINE "320fc5d9fb666ebb1e76a08e63870e87a2063fe9")
execute_process(
  COMMAND git -C "${MUSICD_VCPKG_ROOT}" cat-file -e "${MUSICD_VCPKG_BASELINE}^{commit}"
  RESULT_VARIABLE MUSICD_BASELINE_CHECK
  OUTPUT_QUIET ERROR_QUIET
)
if(MUSICD_BASELINE_CHECK)
  message(FATAL_ERROR
    "vcpkg checkout 缺少 baseline ${MUSICD_VCPKG_BASELINE}；"
    "更新 ${MUSICD_VCPKG_ROOT}，或同步调整 vcpkg.json 的 builtin-baseline")
endif()

# 全部依赖来自 vcpkg manifest（见 vcpkg.json）。
find_package(SOCI CONFIG REQUIRED COMPONENTS Core PostgreSQL SQLite3)
# Drogon 必须放在 SOCI 之后：它的 DrogonConfig.cmake 会把自带 FindSQLite3.cmake
# 塞进 CMAKE_MODULE_PATH，遮住 CMake 内置模块，导致 SQLite3::SQLite3 目标缺失。
find_package(Drogon CONFIG REQUIRED)
find_package(jsoncpp CONFIG REQUIRED)
find_package(GTest CONFIG REQUIRED)
find_package(TagLib CONFIG REQUIRED)
find_package(unofficial-lua CONFIG REQUIRED)
find_package(sol2 CONFIG REQUIRED)
find_package(pugixml CONFIG REQUIRED)
find_package(unofficial-sqlite3 CONFIG REQUIRED)
find_package(PostgreSQL REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(CURL REQUIRED)
find_package(Threads REQUIRED)

# 组件公共头目录。测试 target 仍用它；组件库自身用 target_include_directories
# 的 PUBLIC/PRIVATE 边界，不再依赖这个平铺列表。
set(MUSICD_COMPONENT_INCLUDES
  ${CMAKE_CURRENT_SOURCE_DIR}/src/core/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/io/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/net/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/http/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/db/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/storage/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/plugin/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/media/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/protocol/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/playlist/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/providers/local/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/providers/netease/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/providers/netease/api/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/routing/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/cache/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/streaming/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/api/include
)

# ---------------------------------------------------------------------------
# 组件库。短 target 名 + musicd::<name> ALIAS；PUBLIC 只暴露 include/，
# PRIVATE 加 src/，让私有头不会从别的组件可见。
# ---------------------------------------------------------------------------
function(musicd_component name dir)
  add_library(${name} STATIC ${ARGN})
  add_library(musicd::${name} ALIAS ${name})
  target_include_directories(${name}
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src/${dir}/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/${dir}/src
  )
endfunction()

musicd_component(core core
  ./src/core/src/config.cpp
  ./src/core/src/config_store.cpp
  ./src/core/src/config_file.cpp
  ./src/core/src/json_util.cpp
  ./src/core/src/lua_enums.cpp
  ./src/core/src/mime.cpp
  ./src/core/src/task_pool.cpp
)
target_link_libraries(core
  PUBLIC JsonCpp::JsonCpp Threads::Threads
  PRIVATE unofficial::lua::lua
)

musicd_component(io io
  ./src/io/src/file_stream.cpp
)
target_link_libraries(io PUBLIC musicd::core)

musicd_component(net net
  ./src/net/src/http_client.cpp
  ./src/net/src/cookie_jar.cpp
  ./src/net/src/stream_buffer.cpp
  ./src/net/src/http_stream.cpp
)
target_link_libraries(net
  PUBLIC musicd::core musicd::io Threads::Threads
  PRIVATE CURL::libcurl
)

musicd_component(http http
  ./src/http/src/server.cpp
  ./src/http/src/util.cpp
)
target_link_libraries(http
  PUBLIC musicd::core Drogon::Drogon
  PRIVATE JsonCpp::JsonCpp
)

musicd_component(protocol protocol
  ./src/protocol/src/error.cpp
  ./src/protocol/src/subsonic/envelope.cpp
  ./src/protocol/src/jellyfin/problem.cpp
)
target_link_libraries(protocol
  PUBLIC musicd::core musicd::http
  PRIVATE JsonCpp::JsonCpp
)

musicd_component(db db
  ./src/db/src/db.cpp
  ./src/db/src/session.cpp
  ./src/db/src/soci_session.cpp
  ./src/db/src/schema.cpp
  ./src/db/src/schema_pg.cpp
  ./src/db/src/database.cpp
)
target_link_libraries(db
  PUBLIC musicd::core
  PRIVATE
    SOCI::SOCI
    unofficial::sqlite3::sqlite3
    PostgreSQL::PostgreSQL
    OpenSSL::SSL
    OpenSSL::Crypto
)

musicd_component(storage storage
  ./src/storage/src/http_storage_reader.cpp
)
target_link_libraries(storage
  PUBLIC musicd::core musicd::io
  PRIVATE musicd::net
)

musicd_component(media media
  ./src/media/src/metadata.cpp
  ./src/media/src/stream_metadata.cpp
  ./src/media/src/source_ref.cpp
  ./src/media/src/lyrics_ttml.cpp
  ./src/media/src/amll_ttml.cpp
  ./src/media/src/library_priority.cpp
  ./src/media/src/lyric_parser.cpp
)
target_link_libraries(media
  PUBLIC musicd::core musicd::io TagLib::tag
  PRIVATE pugixml::pugixml JsonCpp::JsonCpp
)

musicd_component(playlist playlist
  ./src/playlist/src/playlist.cpp
)
target_link_libraries(playlist
  PUBLIC musicd::core
  PRIVATE musicd::media JsonCpp::JsonCpp
)

musicd_component(providers_netease_api providers/netease/api
  ./src/providers/netease/api/src/transport.cpp
  ./src/providers/netease/api/src/cookie.cpp
  ./src/providers/netease/api/src/ids.cpp
  ./src/providers/netease/api/src/client.cpp
)
target_link_libraries(providers_netease_api
  PUBLIC musicd::core musicd::media
  PRIVATE musicd::net CURL::libcurl JsonCpp::JsonCpp
)

musicd_component(cache cache
  ./src/cache/src/artwork_cache.cpp
  ./src/cache/src/cache_descriptor.cpp
  ./src/cache/src/cache_library.cpp
  ./src/cache/src/metadata_cache.cpp
  ./src/cache/src/sha256.cpp
)
target_link_libraries(cache
  PUBLIC musicd::core musicd::io musicd::media musicd::db
)

musicd_component(providers_netease providers/netease
  ./src/providers/netease/src/netease_library.cpp
  ./src/providers/netease/src/lyric_parser.cpp
)
target_link_libraries(providers_netease
  PUBLIC
    musicd::core
    musicd::io
    musicd::media
    musicd::cache
    musicd::providers_netease_api
  PRIVATE musicd::net JsonCpp::JsonCpp
)

musicd_component(routing routing
  ./src/routing/src/aspect.cpp
  ./src/routing/src/entity_link.cpp
  ./src/routing/src/library_order.cpp
  ./src/routing/src/router.cpp
  ./src/routing/src/media_router.cpp
  ./src/routing/src/artwork.cpp
  ./src/routing/src/playlist_directory.cpp
)
target_link_libraries(routing
  PUBLIC musicd::core musicd::io musicd::media musicd::db
  PRIVATE musicd::playlist
)

musicd_component(providers_local providers/local
  ./src/providers/local/src/local_library.cpp
)
target_link_libraries(providers_local
  PUBLIC
    musicd::core
    musicd::io
    musicd::media
    musicd::cache
    musicd::db
    musicd::storage
    musicd::playlist
    musicd::providers_netease
  PRIVATE musicd::net musicd::http
)

musicd_component(runtime runtime
  ./src/runtime/src/registry.cpp
  ./src/runtime/src/media_runtime.cpp
  ./src/runtime/src/library_directory.cpp
)
target_link_libraries(runtime
  PUBLIC
    musicd::core
    musicd::media
    musicd::cache
    musicd::routing
    musicd::db
    musicd::storage
  PRIVATE
    musicd::providers_local
    musicd::providers_netease
    musicd::playlist
    JsonCpp::JsonCpp
)

musicd_component(plugin plugin
  ./src/plugin/src/plugin_host.cpp
  ./src/plugin/src/json_convert.cpp
  ./src/plugin/src/byte_io.cpp
)
target_link_libraries(plugin
  PUBLIC musicd::core musicd::io sol2::sol2
  PRIVATE unofficial::lua::lua
)

# 媒体库扩展：把 host.register_library 接到 media_library::LibraryRegistry。
# 核心 plugin 组件不依赖 media，后续其他扩展（如 host.http）也按同样方式拆分。
musicd_component(plugin_media plugin/media
  ./src/plugin/media/src/lua_artwork.cpp
  ./src/plugin/media/src/lua_catalog_reader.cpp
  ./src/plugin/media/src/lua_lyrics.cpp
  ./src/plugin/media/src/lua_info.cpp
  ./src/plugin/media/src/lua_searcher.cpp
  ./src/plugin/media/src/lua_domain_convert.cpp
  ./src/plugin/media/src/lua_playlist_reader.cpp
  ./src/plugin/media/src/lua_playlist_writer.cpp
  ./src/plugin/media/src/lua_stream_resolver.cpp
  ./src/plugin/media/src/lua_library.cpp
  ./src/plugin/media/src/media_library_module.cpp
)
target_link_libraries(plugin_media
  PUBLIC musicd::plugin musicd::media musicd::cache sol2::sol2
  PRIVATE unofficial::lua::lua
)

# HTTP 扩展：向插件注入 host.http。
musicd_component(plugin_http plugin/http
  ./src/plugin/http/src/http_module.cpp
  ./src/plugin/http/src/pending_request.cpp
  ./src/plugin/http/src/url_resolve.cpp
  ./src/plugin/http/src/worker_pool.cpp
)
target_link_libraries(plugin_http
  PUBLIC musicd::plugin musicd::net sol2::sol2
  PRIVATE unofficial::lua::lua
)

# 配置扩展：向插件注入 host.settings（读写插件目录下 settings.json）。
musicd_component(plugin_settings plugin/settings
  ./src/plugin/settings/src/settings_module.cpp
)
target_link_libraries(plugin_settings
  PUBLIC musicd::plugin sol2::sol2
  PRIVATE unofficial::lua::lua
)

# 加密扩展：向插件注入 host.crypto（固定参数的通用底层原语）。
musicd_component(plugin_crypto plugin/crypto
  ./src/plugin/crypto/src/crypto_module.cpp
)
target_link_libraries(plugin_crypto
  PUBLIC musicd::plugin sol2::sol2
  PRIVATE unofficial::lua::lua OpenSSL::Crypto
)

# Web 路由扩展：向插件注入 host.register_static / host.register_action，
# 在 /plugins/<plugin_id>/ 下提供独立静态页面与 POST JSON action。
musicd_component(plugin_web plugin/web
  ./src/plugin/web/src/web_module.cpp
  ./src/plugin/web/src/http_adapter.cpp
  ./src/plugin/web/src/static_handler.cpp
  ./src/plugin/web/src/action_handler.cpp
  ./src/plugin/web/src/action_pool.cpp
)
target_link_libraries(plugin_web
  PUBLIC musicd::plugin musicd::http musicd::protocol sol2::sol2
  PRIVATE unofficial::lua::lua JsonCpp::JsonCpp
)

# 存储扩展：向插件注入 host.storage.open。
musicd_component(plugin_storage plugin/storage
  ./src/plugin/storage/src/storage_module.cpp
)
target_link_libraries(plugin_storage
  PUBLIC musicd::plugin musicd::storage sol2::sol2
  PRIVATE unofficial::lua::lua
)

# 元数据扩展：向插件注入 host.metadata.scan。
musicd_component(plugin_metadata plugin/metadata
  ./src/plugin/metadata/src/metadata_module.cpp
)
target_link_libraries(plugin_metadata
  PUBLIC musicd::plugin musicd::media sol2::sol2
  PRIVATE unofficial::lua::lua
)

# 库注册表扩展：向插件注入 host.library（列库、打开库、写原语与搜索）。
musicd_component(plugin_library plugin/library
  ./src/plugin/library/src/library_module.cpp
)
target_link_libraries(plugin_library
  PUBLIC musicd::plugin musicd::media sol2::sol2
  PRIVATE unofficial::lua::lua
)

musicd_component(streaming streaming
  ./src/streaming/src/stream_http.cpp
  ./src/streaming/src/stream_plan.cpp
  ./src/streaming/src/stream_scheduler.cpp
)
target_link_libraries(streaming
  PUBLIC
    musicd::core
    musicd::io
    musicd::media
    musicd::http
    musicd::protocol
    musicd::runtime
)

musicd_component(api api
  ./src/api/src/subsonic/subsonic.cpp
  ./src/api/src/subsonic/access_log.cpp
  ./src/api/src/subsonic/dto.cpp
  ./src/api/src/subsonic/params.cpp
  ./src/api/src/v1/v1.cpp
  ./src/api/src/jellyfin/ids.cpp
  ./src/api/src/jellyfin/dto.cpp
  ./src/api/src/jellyfin/jellyfin.cpp
)
target_link_libraries(api
  PUBLIC
    musicd::core
    musicd::http
    musicd::protocol
    musicd::media
    musicd::playlist
    musicd::runtime
    musicd::streaming
  PRIVATE
    musicd::db
    JsonCpp::JsonCpp
)

# ---------------------------------------------------------------------------
# 生产可执行文件：只保留入口，其余全部来自组件库。
# ---------------------------------------------------------------------------
add_executable(musicd ./src/musicd.cpp)
target_compile_options(musicd PRIVATE -g)
target_link_libraries(musicd PRIVATE
  musicd::api
  musicd::runtime
  musicd::streaming
  musicd::providers_local
  musicd::providers_netease
  musicd::providers_netease_api
  musicd::playlist
  musicd::cache
  musicd::routing
  musicd::db
  musicd::storage
  musicd::net
  musicd::http
  musicd::protocol
  musicd::media
  musicd::io
  musicd::core
  musicd::plugin
  musicd::plugin_media
  musicd::plugin_http
  musicd::plugin_settings
  musicd::plugin_crypto
  musicd::plugin_web
  musicd::plugin_storage
  musicd::plugin_metadata
  musicd::plugin_library
  Drogon::Drogon
  JsonCpp::JsonCpp
  SOCI::SOCI
  unofficial::sqlite3::sqlite3
  TagLib::tag
  pugixml::pugixml
  PostgreSQL::PostgreSQL
  OpenSSL::SSL
  OpenSSL::Crypto
  CURL::libcurl
  Threads::Threads
)

# ---------------------------------------------------------------------------
# 测试程序（C++）：test/ 目录。均为独立可执行文件，手工运行。
# 集成测试由 test/run_integration.sh 串联：fake_storage + test_fixture + musicd。
# ---------------------------------------------------------------------------
add_executable(playlist_test ./test/playlist_test.cpp)
target_link_libraries(playlist_test PRIVATE musicd::core Drogon::Drogon JsonCpp::JsonCpp)
target_include_directories(playlist_test PRIVATE
  ${MUSICD_COMPONENT_INCLUDES}
  ${CMAKE_CURRENT_SOURCE_DIR}/test
)
musicd_test_target(playlist_test)

add_executable(lyrics_test ./test/lyrics_test.cpp)
target_link_libraries(lyrics_test PRIVATE musicd::core Drogon::Drogon JsonCpp::JsonCpp)
target_include_directories(lyrics_test PRIVATE
  ${MUSICD_COMPONENT_INCLUDES}
  ${CMAKE_CURRENT_SOURCE_DIR}/test
)
musicd_test_target(lyrics_test)

add_executable(artists_test ./test/artists_test.cpp)
target_link_libraries(artists_test PRIVATE musicd::core Drogon::Drogon JsonCpp::JsonCpp)
target_include_directories(artists_test PRIVATE
  ${MUSICD_COMPONENT_INCLUDES}
  ${CMAKE_CURRENT_SOURCE_DIR}/test
)
musicd_test_target(artists_test)

add_executable(storage_test ./test/storage_test.cpp)
target_link_libraries(storage_test PRIVATE musicd::core Drogon::Drogon JsonCpp::JsonCpp)
target_include_directories(storage_test PRIVATE
  ${MUSICD_COMPONENT_INCLUDES}
  ${CMAKE_CURRENT_SOURCE_DIR}/test
)
musicd_test_target(storage_test)

# 跨库取流：本地曲目在 entity_link 上挂到网易云，验证 Router 的回退链。
# 由 run_integration.sh 驱动，**不**注册进 CTest。
add_executable(cross_library_test ./test/cross_library_test.cpp)
target_link_libraries(cross_library_test PRIVATE musicd::core Drogon::Drogon JsonCpp::JsonCpp)
target_include_directories(cross_library_test PRIVATE
  ${MUSICD_COMPONENT_INCLUDES}
  ${CMAKE_CURRENT_SOURCE_DIR}/test
)
musicd_test_target(cross_library_test)

# 第三方门面（Subsonic / Jellyfin）字节出口：push/chunked 契约与协议信封。
# 由 run_integration.sh 驱动，**不**注册进 CTest。
add_executable(third_party_test ./test/third_party_test.cpp)
target_link_libraries(third_party_test PRIVATE musicd::core Drogon::Drogon JsonCpp::JsonCpp)
target_include_directories(third_party_test PRIVATE
  ${MUSICD_COMPONENT_INCLUDES}
  ${CMAKE_CURRENT_SOURCE_DIR}/test
)
musicd_test_target(third_party_test)

# 流式取消：客户端读到一半断开后，worker 与上游要及时释放。
# 由 run_integration.sh 驱动，**不**注册进 CTest。
add_executable(stream_cancel_test ./test/stream_cancel_test.cpp)
target_link_libraries(stream_cancel_test PRIVATE musicd::core Drogon::Drogon JsonCpp::JsonCpp)
target_include_directories(stream_cancel_test PRIVATE
  ${MUSICD_COMPONENT_INCLUDES}
  ${CMAKE_CURRENT_SOURCE_DIR}/test
)
musicd_test_target(stream_cancel_test)

# 网易云 PlaylistWriter：直连 fake_netease，不经过 musicd HTTP 写路由。
add_executable(netease_playlist_write_integration
  ./test/netease_playlist_write_integration.cpp
)
target_link_libraries(netease_playlist_write_integration PRIVATE
  musicd::providers_netease
  musicd::providers_netease_api
  musicd::cache
  musicd::media
  musicd::core
  Drogon::Drogon
  JsonCpp::JsonCpp
)
target_include_directories(netease_playlist_write_integration PRIVATE
  ${MUSICD_COMPONENT_INCLUDES}
  ${CMAKE_CURRENT_SOURCE_DIR}/test
)
musicd_test_target(netease_playlist_write_integration)

# 假存储服务：按实体 id 返回确定字节，并带控制端点。
add_executable(fake_storage ./test/fake_storage.cpp)
target_link_libraries(fake_storage PRIVATE Drogon::Drogon)
target_include_directories(fake_storage PRIVATE
  ${MUSICD_COMPONENT_INCLUDES}
  ${CMAKE_CURRENT_SOURCE_DIR}/test
)
musicd_test_target(fake_storage)

# 假 PostgreSQL 服务端：纯 POSIX socket 实现最小 wire protocol，
# 让集成测试在没有真实数据库的环境里也能跑。不链接 Drogon / SOCI。
add_executable(fake_pg ./test/fake_pg/fake_pg.cpp)
musicd_test_target(fake_pg)

# 假网易云 API：只实现 musicd 会打到的端点，端口由内核分配并打印到 stdout。
add_executable(fake_netease ./test/fake_netease.cpp)
target_link_libraries(fake_netease PRIVATE Drogon::Drogon)
target_include_directories(fake_netease PRIVATE
  ${MUSICD_COMPONENT_INCLUDES}
  ${CMAKE_CURRENT_SOURCE_DIR}/test
)
musicd_test_target(fake_netease)

# 夹具写入/清理：直接连中央库，复用 config/db/schema/storage。
add_executable(test_fixture ./test/test_fixture.cpp)
target_link_libraries(test_fixture PRIVATE
  musicd::core
  musicd::db
  Drogon::Drogon
  JsonCpp::JsonCpp
  SOCI::SOCI
  unofficial::sqlite3::sqlite3
  PostgreSQL::PostgreSQL
  OpenSSL::SSL
  OpenSSL::Crypto
)
target_include_directories(test_fixture PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/test
)
musicd_test_target(test_fixture)

# AMLL TTML 单测已并入 unit_tests（见 test/unit/CMakeLists.txt）。

# 单元测试（GTest）独立目录，后续测试直接加源文件。
add_subdirectory(test/unit)
