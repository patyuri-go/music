# 单元测试（GTest）。
#
# 这里的测试不读 config.json、不连主库、不访问网络；缓存库用例只使用
# 每个用例自己的临时目录与临时 SQLite 文件。
# 后续新增模块测试时，把源文件加到 unit_tests 即可，CTest 会自动发现用例。

# jsoncpp 是网易云客户端的直接依赖；生产构建通过 Drogon 传递拿到它，
# 测试是新的直接消费者，所以在这里显式声明。
find_package(jsoncpp CONFIG REQUIRED)

add_executable(unit_tests
  ./source_ref_test.cpp
  ./amll_ttml_test.cpp
  ./netease_client_numeric_test.cpp
  ./json_util_test.cpp
  ./router_test.cpp
  ./registry_test.cpp
  ./request_cancel_test.cpp
  ./http_api_pool_test.cpp
  ./http_blocking_test.cpp
  ./byte_stream_test.cpp
  ./http_stream_buffer_test.cpp
  ./stream_plan_test.cpp
  ./stream_scheduler_test.cpp
  ./stream_cancel_test.cpp
  ./cache_library_test.cpp
  ./artwork_cache_test.cpp
  ./netease_artwork_cache_test.cpp
  ./netease_live_test.cpp
  ${PROJECT_SOURCE_DIR}/src/providers/netease/api/src/client.cpp
  ${PROJECT_SOURCE_DIR}/src/providers/netease/api/src/ids.cpp
  ${PROJECT_SOURCE_DIR}/src/providers/netease/api/src/transport.cpp
  ${PROJECT_SOURCE_DIR}/src/core/src/json_util.cpp
  ${PROJECT_SOURCE_DIR}/src/db/src/db.cpp
  ${PROJECT_SOURCE_DIR}/src/db/src/session.cpp
  ${PROJECT_SOURCE_DIR}/src/db/src/soci_session.cpp
  ${PROJECT_SOURCE_DIR}/src/http/src/api_pool.cpp
  ${PROJECT_SOURCE_DIR}/src/http/src/server.cpp
  ${PROJECT_SOURCE_DIR}/src/media/src/source_ref.cpp
  ${PROJECT_SOURCE_DIR}/src/routing/src/aspect.cpp
  ${PROJECT_SOURCE_DIR}/src/runtime/src/registry.cpp
  ${PROJECT_SOURCE_DIR}/src/routing/src/router.cpp
  ${PROJECT_SOURCE_DIR}/src/routing/src/media_router.cpp
  ${PROJECT_SOURCE_DIR}/src/io/src/file_stream.cpp
  ${PROJECT_SOURCE_DIR}/src/net/src/http_stream.cpp
  ${PROJECT_SOURCE_DIR}/src/cache/src/artwork_cache.cpp
  ${PROJECT_SOURCE_DIR}/src/cache/src/cache_descriptor.cpp
  ${PROJECT_SOURCE_DIR}/src/cache/src/cache_library.cpp
  ${PROJECT_SOURCE_DIR}/src/providers/netease/src/lyric_parser.cpp
  ${PROJECT_SOURCE_DIR}/src/providers/netease/src/netease_library.cpp
  ${PROJECT_SOURCE_DIR}/src/cache/src/sha256.cpp
  ${PROJECT_SOURCE_DIR}/src/net/src/http_client.cpp
  ${PROJECT_SOURCE_DIR}/src/net/src/stream_buffer.cpp
  ${PROJECT_SOURCE_DIR}/src/streaming/src/stream_plan.cpp
  ${PROJECT_SOURCE_DIR}/src/streaming/src/stream_scheduler.cpp
  ${PROJECT_SOURCE_DIR}/src/media/src/amll_ttml.cpp
)

target_include_directories(unit_tests PRIVATE
  ${MUSICD_COMPONENT_INCLUDES}
  ${PROJECT_SOURCE_DIR}/src/net/src
  ${PROJECT_SOURCE_DIR}/src/http/src
)

target_link_libraries(unit_tests PRIVATE
  GTest::gtest_main
  Drogon::Drogon
  JsonCpp::JsonCpp
  pugixml::pugixml
  CURL::libcurl
  SOCI::SOCI
  unofficial::sqlite3::sqlite3
  OpenSSL::Crypto
)

set_target_properties(unit_tests PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${MUSICD_TEST_BIN_DIR}"
)

include(GoogleTest)
gtest_discover_tests(unit_tests)