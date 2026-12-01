include(FetchContent)

set(GRAPH_BUILD_EXAMPLES OFF)
set(BUILD_TESTING OFF)
FetchContent_Declare(graph
  SOURCE_DIR "${robot_node_plugins_SOURCE_DIR}/../external/graph"
  BINARY_DIR "${CMAKE_BINARY_DIR}/external/graph")
FetchContent_MakeAvailable(graph)
# CMake 3.22 requires setting this on the populated directory.
set_property(DIRECTORY "${graph_BINARY_DIR}" PROPERTY EXCLUDE_FROM_ALL TRUE)

add_library(robot_node_support INTERFACE)
target_include_directories(robot_node_support INTERFACE
  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/nodes" "${NLOHMANN_JSON_INCLUDE_DIR}")
target_link_libraries(robot_node_support INTERFACE
  Graph::PluginSDK robot_client::robot_client)
