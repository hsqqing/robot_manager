set(GRAPH_EXAMPLE_OUTPUT_DIR "${CMAKE_BINARY_DIR}/examples")

function(graph_add_example target source)
  add_executable(${target} ${source})
  target_link_libraries(${target} PRIVATE graph_core)
  set_target_properties(${target} PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${GRAPH_EXAMPLE_OUTPUT_DIR}")
endfunction()

graph_add_example(graph_model_example model/main.cc)
target_include_directories(graph_model_example PRIVATE
  "${NLOHMANN_JSON_INCLUDE_DIR}")

graph_add_example(graph_runtime_example runtime/main.cc)
graph_add_example(graph_streaming_example streaming/main.cc)
graph_add_example(graph_queue_example queue/main.cc)
graph_add_example(graph_scheduler_example scheduler/main.cc)
graph_add_example(graph_message_bus_example message_bus/main.cc)

add_library(graph_c_abi_plugin SHARED plugins/c_abi/plugin.cc)
target_include_directories(graph_c_abi_plugin PRIVATE
  "${PROJECT_SOURCE_DIR}/include" "${NLOHMANN_JSON_INCLUDE_DIR}")
set_target_properties(graph_c_abi_plugin PROPERTIES
  LIBRARY_OUTPUT_DIRECTORY "${GRAPH_EXAMPLE_OUTPUT_DIR}")
graph_add_example(graph_c_abi_example plugins/c_abi/host.cc)
add_dependencies(graph_c_abi_example graph_c_abi_plugin)

add_library(graph_cpp_sdk_plugin SHARED plugins/cpp_sdk/plugin.cc)
target_include_directories(graph_cpp_sdk_plugin PRIVATE
  "${PROJECT_SOURCE_DIR}/include")
set_target_properties(graph_cpp_sdk_plugin PROPERTIES
  LIBRARY_OUTPUT_DIRECTORY "${GRAPH_EXAMPLE_OUTPUT_DIR}")
graph_add_example(graph_cpp_sdk_example plugins/cpp_sdk/host.cc)
add_dependencies(graph_cpp_sdk_example graph_cpp_sdk_plugin)

graph_add_example(graph_inspect inspect/main.cc)

if(UNIX AND NOT APPLE)
  # The C++ SDK intentionally binds graph_core symbols exported by the host.
  target_link_options(graph_cpp_sdk_example PRIVATE -Wl,--export-dynamic)
  target_link_options(graph_inspect PRIVATE -Wl,--export-dynamic)
endif()
