# 目录回调冒烟测试加入 unit_tests；压力测试是独立手动目标，不注册 CTest。

target_sources(unit_tests PRIVATE smoke_test.cpp)

add_executable(plugin_catalog_stress_test stress_test.cpp)
target_include_directories(plugin_catalog_stress_test PRIVATE
  ${MUSICD_COMPONENT_INCLUDES}
  ${PROJECT_SOURCE_DIR}/src/net/src
  ${PROJECT_SOURCE_DIR}/src/http/src
)
target_link_libraries(plugin_catalog_stress_test PRIVATE
  musicd::core
  musicd::media
  musicd::net
  musicd::plugin
  musicd::plugin_media
  musicd::plugin_http
  musicd::runtime
  unofficial::lua::lua
  Threads::Threads
)
set_target_properties(plugin_catalog_stress_test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${MUSICD_TEST_BIN_DIR}"
)
