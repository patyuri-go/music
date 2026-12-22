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
  ./task_pool_test.cpp
  ./http_blocking_test.cpp
  ./byte_stream_test.cpp
  ./byte_io_test.cpp
  ./http_stream_buffer_test.cpp
  ./stream_plan_test.cpp
  ./stream_scheduler_test.cpp
  ./stream_cancel_test.cpp
  ./cache_library_test.cpp
  ./artwork_cache_test.cpp
  ./netease_artwork_cache_test.cpp
  ./netease_metadata_cache_test.cpp
  ./local_metadata_cache_test.cpp
  ./local_library_writer_test.cpp
  ./storage_reader_test.cpp
  ./netease_live_test.cpp
  ./http_transport_injection_test.cpp
  ./http_client_transport_error_test.cpp
  ./metadata_cache_test.cpp
  ./config_store_test.cpp
  ./config_file_test.cpp
  ./config_priority_test.cpp
  ./config_plugins_test.cpp
  ./library_order_test.cpp
  ./cookie_test.cpp
  ./netease_cookie_test.cpp
  ./netease_playlist_write_test.cpp
  ./playlist_directory_write_test.cpp
  ./playlist_directory_batch_test.cpp
  ./track_batch_router_test.cpp
  ./media_runtime_options_test.cpp
  ./component_headers_test.cpp
  ./plugin_host_test.cpp
  ./plugin_byte_io_test.cpp
  ./plugin_media_module_test.cpp
  ./plugin_http_module_test.cpp
  ./plugin_http_cookie_jar_test.cpp
  ./plugin_settings_module_test.cpp
  ./plugin_crypto_module_test.cpp
  ./plugin_web_module_test.cpp
  ./plugin/web/http_adapter_test.cpp
  ./plugin/web/http_adapter_route_test.cpp
  ./plugin_startup_integration_test.cpp
  ./lua_enums_test.cpp
  ./plugin/storage/storage_module_test.cpp
  ./plugin/metadata/metadata_module_test.cpp
  ./plugin/library/library_registry_module_test.cpp
)

target_include_directories(unit_tests PRIVATE
  ${MUSICD_COMPONENT_INCLUDES}
  ${PROJECT_SOURCE_DIR}/src/net/src
  ${PROJECT_SOURCE_DIR}/src/http/src
  ${PROJECT_SOURCE_DIR}/src/plugin/web/src
  ${CMAKE_CURRENT_SOURCE_DIR}/plugin
)

target_compile_definitions(unit_tests PRIVATE
  MUSICD_TEST_AUDIO_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/plugin/fixtures/audio"
)

target_link_libraries(unit_tests PRIVATE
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
  unofficial::lua::lua
  GTest::gtest_main
  Drogon::Drogon
  JsonCpp::JsonCpp
  pugixml::pugixml
  CURL::libcurl
  SOCI::SOCI
  unofficial::sqlite3::sqlite3
  PostgreSQL::PostgreSQL
  OpenSSL::SSL
  OpenSSL::Crypto
  TagLib::tag
  Threads::Threads
)

set_target_properties(unit_tests PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${MUSICD_TEST_BIN_DIR}"
)

add_subdirectory(plugin_catalog)

include(GoogleTest)
gtest_discover_tests(unit_tests)
