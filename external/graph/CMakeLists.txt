cmake_minimum_required(VERSION 3.16)
project(graph LANGUAGES CXX)
include(CTest)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
find_path(NLOHMANN_JSON_INCLUDE_DIR nlohmann/json.hpp REQUIRED)
find_package(Threads REQUIRED)
add_library(graph_abi INTERFACE)
add_library(Graph::ABI ALIAS graph_abi)
target_include_directories(graph_abi INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
set_target_properties(graph_abi PROPERTIES EXPORT_NAME ABI)

add_library(graph_plugin_sdk STATIC src/plugin_sdk.cc src/node_context.cc src/cancellation.cc)
add_library(Graph::PluginSDK ALIAS graph_plugin_sdk)
set_target_properties(graph_plugin_sdk PROPERTIES POSITION_INDEPENDENT_CODE ON EXPORT_NAME PluginSDK)
target_link_libraries(graph_plugin_sdk PUBLIC graph_abi Threads::Threads)
target_include_directories(graph_plugin_sdk PRIVATE ${NLOHMANN_JSON_INCLUDE_DIR})
target_compile_options(graph_plugin_sdk PRIVATE -Wall -Wextra -Wpedantic)

add_library(graph_core STATIC
  src/queue.cc src/node_runner.cc src/graph_spec.cc src/graph_loader.cc
  src/workflow_runtime.cc src/scheduler.cc
  src/node_registry.cc src/graph_validation.cc
  src/plugin_loader.cc src/message_bus.cc)
add_library(Graph::Core ALIAS graph_core)
target_include_directories(graph_core PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_include_directories(graph_core PRIVATE ${NLOHMANN_JSON_INCLUDE_DIR})
set_target_properties(graph_core PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_compile_options(graph_core PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(graph_core PUBLIC graph_plugin_sdk)

add_library(graph_embed SHARED src/embed_api.cc)
target_link_libraries(graph_embed PRIVATE graph_core)
target_include_directories(graph_embed PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_include_directories(graph_embed PRIVATE ${NLOHMANN_JSON_INCLUDE_DIR})
set_target_properties(graph_embed PROPERTIES OUTPUT_NAME graph)

option(GRAPH_BUILD_EXAMPLES "Build graph usage examples" ON)
if(GRAPH_BUILD_EXAMPLES)
  add_subdirectory(examples)
endif()

if(UNIX AND NOT APPLE)
  target_link_libraries(graph_core PRIVATE dl)
endif()

if(BUILD_TESTING)
function(graph_add_test target source)
  add_executable(${target} ${source})
  target_link_libraries(${target} PRIVATE graph_core)
  target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  add_test(NAME ${target} COMMAND ${target})
endfunction()

graph_add_test(graph_test_status tests/common/status_test.cc)
graph_add_test(graph_test_parameter_buffer_event
  tests/model/parameter_buffer_event_test.cc)
graph_add_test(graph_test_graph_loader tests/model/graph_loader_test.cc)
graph_add_test(graph_test_queue tests/runtime/queue_test.cc)
graph_add_test(graph_test_scheduler tests/runtime/scheduler_test.cc)
graph_add_test(graph_test_message_bus tests/transport/message_bus_test.cc)
graph_add_test(graph_test_node_registry tests/plugin/node_registry_test.cc)
graph_add_test(graph_test_plugin_sdk tests/plugin/plugin_sdk_test.cc)
add_library(graph_test_runtime_service_plugin MODULE tests/plugin/runtime_service_plugin.cc)
target_link_libraries(graph_test_runtime_service_plugin PRIVATE graph_core)
target_include_directories(graph_test_runtime_service_plugin PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
add_executable(graph_test_runtime_services tests/plugin/runtime_services_test.cc)
target_link_libraries(graph_test_runtime_services PRIVATE graph_core)
target_include_directories(graph_test_runtime_services PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME graph_test_runtime_services COMMAND graph_test_runtime_services
  $<TARGET_FILE:graph_test_runtime_service_plugin>)
graph_add_test(graph_test_workflow tests/integration/workflow_test.cc)
graph_add_test(graph_test_lifecycle_race
  tests/integration/lifecycle_race_test.cc)

add_library(graph_test_echo_plugin SHARED examples/plugins/c_abi/plugin.cc)
target_include_directories(graph_test_echo_plugin PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/include ${NLOHMANN_JSON_INCLUDE_DIR})

add_executable(graph_test_plugin_loader tests/plugin/plugin_loader_test.cc)
target_link_libraries(graph_test_plugin_loader PRIVATE graph_core)
target_include_directories(graph_test_plugin_loader PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME graph_test_plugin_loader COMMAND graph_test_plugin_loader
  $<TARGET_FILE:graph_test_echo_plugin>)

add_library(graph_demo_nodes SHARED examples/embed_nodes/plugin.cc)
target_include_directories(graph_demo_nodes PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/include ${NLOHMANN_JSON_INCLUDE_DIR})
add_executable(graph_test_embed tests/embed/embed_api_test.cc)
target_link_libraries(graph_test_embed PRIVATE graph_embed)
target_include_directories(graph_test_embed PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_dependencies(graph_test_embed graph_demo_nodes)
add_test(NAME graph_test_embed COMMAND graph_test_embed
  $<TARGET_FILE:graph_demo_nodes>)
endif()

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
set_target_properties(graph_core PROPERTIES EXPORT_NAME Core)
set_target_properties(graph_plugin_sdk PROPERTIES EXPORT_NAME PluginSDK)
install(TARGETS graph_core graph_plugin_sdk graph_abi EXPORT GraphTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT GraphTargets NAMESPACE Graph:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/Graph)
configure_package_config_file(cmake/GraphConfig.cmake.in
  ${CMAKE_CURRENT_BINARY_DIR}/GraphConfig.cmake
  INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/Graph)
write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/GraphConfigVersion.cmake
  VERSION 1.0.0 COMPATIBILITY ExactVersion)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/GraphConfig.cmake
  ${CMAKE_CURRENT_BINARY_DIR}/GraphConfigVersion.cmake
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/Graph)
