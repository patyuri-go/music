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
#
# 旧行为是全部输出到仓库根，导致根目录堆满二进制且 .gitignore 需要逐条列举。
# 这里用全局默认值管生产 target，测试 target 用 musicd_test_target() 覆盖。
# ---------------------------------------------------------------------------
set(MUSICD_BIN_DIR "${CMAKE_BINARY_DIR}/bin")
set(MUSICD_TEST_BIN_DIR "${MUSICD_BIN_DIR}/test")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${MUSICD_BIN_DIR}")

# 测试/测试辅助程序统一输出目录。
function(musicd_test_target target)
  set_target_properties(${target} PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${MUSICD_TEST_BIN_DIR}"
  )
endfunction()

# ---------------------------------------------------------------------------
# vcpkg manifest 模式
#
# 依赖版本由 vcpkg.json 的 builtin-baseline 决定；外部 checkout 必须包含该
# commit，否则 registry 里的 versions 与实际可安装的 port 不一致，问题会推迟
# 到构建期才暴露。这里在 configure 阶段做一次廉价的预检。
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

set(MUSICD_COMPONENT_INCLUDES
  ${CMAKE_CURRENT_SOURCE_DIR}/src/core/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/io/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/net/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/http/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/db/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/content/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/media/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/protocol/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/providers/local/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/providers/netease/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/providers/netease/api/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/routing/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/cache/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/streaming/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/api/include
)

add_executable(musicd
  ./src/core/src/config.cpp
  ./src/core/src/json_util.cpp
  ./src/db/src/db.cpp
  ./src/db/src/session.cpp
  ./src/db/src/soci_session.cpp
  ./src/db/src/schema.cpp
  ./src/db/src/schema_pg.cpp
  ./src/db/src/storage.cpp
  ./src/db/src/database.cpp
  ./src/media/src/metadata.cpp
  ./src/media/src/source_ref.cpp
  ./src/media/src/lyrics_ttml.cpp
  ./src/media/src/amll_ttml.cpp
  ./src/net/src/http_client.cpp
  ./src/net/src/stream_buffer.cpp
  ./src/net/src/http_stream.cpp
  ./src/io/src/file_stream.cpp
  ./src/http/src/util.cpp
  ./src/http/src/server.cpp
  ./src/http/src/api_pool.cpp
  ./src/protocol/src/error.cpp
  ./src/protocol/src/subsonic/envelope.cpp
  ./src/protocol/src/jellyfin/problem.cpp
  ./src/content/src/client.cpp
  ./src/musicd.cpp
  ./src/providers/local/src/local_library.cpp
  ./src/runtime/src/registry.cpp
  ./src/runtime/src/media_runtime.cpp
  ./src/runtime/src/library_directory.cpp
  ./src/routing/src/aspect.cpp
  ./src/routing/src/entity_link.cpp
  ./src/routing/src/router.cpp
  ./src/routing/src/media_router.cpp
  ./src/routing/src/artwork.cpp
  ./src/routing/src/playlist_directory.cpp
  ./src/cache/src/artwork_cache.cpp
  ./src/cache/src/cache_descriptor.cpp
  ./src/cache/src/cache_library.cpp
  ./src/cache/src/sha256.cpp
  ./src/providers/netease/src/netease_library.cpp
  ./src/providers/netease/src/lyric_parser.cpp
  ./src/providers/netease/api/src/transport.cpp
  ./src/providers/netease/api/src/ids.cpp
  ./src/providers/netease/api/src/client.cpp
  ./src/streaming/src/stream_http.cpp
  ./src/streaming/src/stream_plan.cpp
  ./src/streaming/src/stream_scheduler.cpp
  ./src/api/src/subsonic/subsonic.cpp
  ./src/api/src/subsonic/access_log.cpp
  ./src/api/src/subsonic/dto.cpp
  ./src/api/src/subsonic/params.cpp
  ./src/api/src/v1/v1.cpp
  ./src/api/src/jellyfin/ids.cpp
  ./src/api/src/jellyfin/dto.cpp
  ./src/api/src/jellyfin/jellyfin.cpp
  ./src/api/src/playlist/playlist.cpp
)

# 全部依赖来自 vcpkg manifest（见 vcpkg.json）。
find_package(SOCI CONFIG REQUIRED COMPONENTS Core PostgreSQL SQLite3)
# Drogon 必须放在 SOCI 之后：它的 DrogonConfig.cmake 会把自带 FindSQLite3.cmake
# 塞进 CMAKE_MODULE_PATH，遮住 CMake 内置模块，导致 SQLite3::SQLite3 目标缺失。
find_package(Drogon CONFIG REQUIRED)
find_package(GTest CONFIG REQUIRED)
find_package(TagLib CONFIG REQUIRED)
find_package(pugixml CONFIG REQUIRED)
find_package(unofficial-sqlite3 CONFIG REQUIRED)
find_package(PostgreSQL REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(CURL REQUIRED)

target_compile_options(musicd PRIVATE -g)

# sqlite3 直接用于 src/db/soci_session.cpp（#include <sqlite3.h>），
# 除 SOCI 的后端传递外再显式链接一次，保证头文件路径可用。
target_link_libraries(musicd PRIVATE
  Drogon::Drogon
  SOCI::SOCI
  unofficial::sqlite3::sqlite3
  TagLib::tag
  pugixml::pugixml
  PostgreSQL::PostgreSQL
  OpenSSL::SSL
  OpenSSL::Crypto
  CURL::libcurl
)

target_include_directories(musicd PRIVATE
  ${MUSICD_COMPONENT_INCLUDES}
)

# 测试程序（C++）：test/ 目录。均为独立可执行文件，手工运行。
# 集成测试由 test/run_integration.sh 串联：fake_storage + test_fixture + musicd。

add_executable(playlist_test
  ./test/playlist_test.cpp
  ./src/core/src/json_util.cpp
)
target_link_libraries(playlist_test PRIVATE Drogon::Drogon)
target_include_directories(playlist_test PRIVATE
  ${MUSICD_COMPONENT_INCLUDES}
  ${CMAKE_CURRENT_SOURCE_DIR}/test
)
musicd_test_target(playlist_test)

add_executable(lyrics_test
  ./test/lyrics_test.cpp
  ./src/core/src/json_util.cpp
)
target_link_libraries(lyrics_test PRIVATE Drogon::Drogon)
target_include_directories(lyrics_test PRIVATE
  ${MUSICD_COMPONENT_INCLUDES}
  ${CMAKE_CURRENT_SOURCE_DIR}/test
)
musicd_test_target(lyrics_test)

add_executable(artists_test
  ./test/artists_test.cpp
  ./src/core/src/json_util.cpp
)
target_link_libraries(artists_test PRIVATE Drogon::Drogon)
target_include_directories(artists_test PRIVATE
  ${MUSICD_COMPONENT_INCLUDES}
  ${CMAKE_CURRENT_SOURCE_DIR}/test
)
musicd_test_target(artists_test)

add_executable(storage_test
  ./test/storage_test.cpp
  ./src/core/src/json_util.cpp
)
target_link_libraries(storage_test PRIVATE Drogon::Drogon)
target_include_directories(storage_test PRIVATE
  ${MUSICD_COMPONENT_INCLUDES}
  ${CMAKE_CURRENT_SOURCE_DIR}/test
)
musicd_test_target(storage_test)

# 跨库取流：本地曲目在 entity_link 上挂到网易云，验证 Router 的回退链。
# 由 run_integration.sh 驱动，**不**注册进 CTest。
add_executable(cross_library_test
  ./test/cross_library_test.cpp
  ./src/core/src/json_util.cpp
)
target_link_libraries(cross_library_test PRIVATE Drogon::Drogon)
target_include_directories(cross_library_test PRIVATE
  ${MUSICD_COMPONENT_INCLUDES}
  ${CMAKE_CURRENT_SOURCE_DIR}/test
)
musicd_test_target(cross_library_test)

# 第三方门面（Subsonic / Jellyfin）字节出口：push/chunked 契约与协议信封。
# 由 run_integration.sh 驱动，**不**注册进 CTest。
add_executable(third_party_test
  ./test/third_party_test.cpp
  ./src/core/src/json_util.cpp
)
target_link_libraries(third_party_test PRIVATE Drogon::Drogon JsonCpp::JsonCpp)
target_include_directories(third_party_test PRIVATE
  ${MUSICD_COMPONENT_INCLUDES}
  ${CMAKE_CURRENT_SOURCE_DIR}/test
)
musicd_test_target(third_party_test)

# 流式取消：客户端读到一半断开后，worker 与上游要及时释放。
# 由 run_integration.sh 驱动，**不**注册进 CTest。
add_executable(stream_cancel_test
  ./test/stream_cancel_test.cpp
  ./src/core/src/json_util.cpp
)
target_link_libraries(stream_cancel_test PRIVATE Drogon::Drogon)
target_include_directories(stream_cancel_test PRIVATE
  ${MUSICD_COMPONENT_INCLUDES}
  ${CMAKE_CURRENT_SOURCE_DIR}/test
)
musicd_test_target(stream_cancel_test)

# 假存储服务：按实体 id 返回确定字节，并带控制端点。
add_executable(fake_storage
  ./test/fake_storage.cpp
)
target_link_libraries(fake_storage PRIVATE Drogon::Drogon)
target_include_directories(fake_storage PRIVATE
  ${MUSICD_COMPONENT_INCLUDES}
  ${CMAKE_CURRENT_SOURCE_DIR}/test
)
musicd_test_target(fake_storage)

# 假 PostgreSQL 服务端：纯 POSIX socket 实现最小 wire protocol，
# 让集成测试在没有真实数据库的环境里也能跑。不链接 Drogon / SOCI。
add_executable(fake_pg
  ./test/fake_pg/fake_pg.cpp
)
musicd_test_target(fake_pg)

# 假网易云 API：只实现 musicd 会打到的端点，端口由内核分配并打印到 stdout。
add_executable(fake_netease
  ./test/fake_netease.cpp
)
target_link_libraries(fake_netease PRIVATE Drogon::Drogon)
target_include_directories(fake_netease PRIVATE
  ${MUSICD_COMPONENT_INCLUDES}
  ${CMAKE_CURRENT_SOURCE_DIR}/test
)
musicd_test_target(fake_netease)

# 夹具写入/清理：直接连中央库，复用 config/db/schema/storage。
add_executable(test_fixture
  ./test/test_fixture.cpp
  ./src/core/src/config.cpp
  ./src/core/src/json_util.cpp
  ./src/db/src/db.cpp
  ./src/db/src/session.cpp
  ./src/db/src/soci_session.cpp
  ./src/db/src/schema.cpp
  ./src/db/src/schema_pg.cpp
  ./src/db/src/database.cpp
  ./src/db/src/storage.cpp
)
target_link_libraries(test_fixture PRIVATE
  Drogon::Drogon
  SOCI::SOCI
  unofficial::sqlite3::sqlite3
  PostgreSQL::PostgreSQL
)
target_include_directories(test_fixture PRIVATE
  ${MUSICD_COMPONENT_INCLUDES}
  ${CMAKE_CURRENT_SOURCE_DIR}/test
)
musicd_test_target(test_fixture)

# AMLL TTML 单测已并入 unit_tests（见 test/unit/CMakeLists.txt）。

# 单元测试（GTest）独立目录，后续测试直接加源文件。
add_subdirectory(test/unit)
