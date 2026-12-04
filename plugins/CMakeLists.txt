cmake_minimum_required(VERSION 3.22)
project(robot_node_plugins LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(PROJECT_IS_TOP_LEVEL)
  add_compile_options("-fmacro-prefix-map=${CMAKE_CURRENT_SOURCE_DIR}/=plugins/")
endif()
include(GNUInstallDirs)
find_package(Threads REQUIRED)

set(ROBOT_PLUGIN_PROTO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../api/proto" CACHE PATH
    "Directory containing the robot/v1 protobuf schemas")
set(ROBOT_PLUGIN_TEST_SERVER "" CACHE FILEPATH
    "Mock-enabled robot-manager executable for the plugin integration test")
include("${CMAKE_CURRENT_SOURCE_DIR}/RobotPlugins.cmake")

add_subdirectory(robot_runtime)
foreach(node move_j move_l move_c hold resume stop set_speed clear_fault
    run_program io_read io_write read_alarms read_state wait_di)
  add_subdirectory(${node})
endforeach()

get_property(robot_node_targets GLOBAL PROPERTY ROBOT_GRAPH_NODE_TARGETS)
add_custom_target(robot_plugins DEPENDS robot_runtime ${robot_node_targets})

set(robot_plugin_test_server "${ROBOT_PLUGIN_TEST_SERVER}")
if(NOT robot_plugin_test_server AND TARGET robot-manager AND ROBOT_BUILD_TESTS
   AND ROBOT_ENABLE_MOCK AND ROBOT_ENABLE_GRPC)
  set(robot_plugin_test_server "$<TARGET_FILE:robot-manager>")
endif()
if(robot_plugin_test_server)
  enable_testing()
  add_subdirectory(robot_runtime/tests)
endif()
