find_package(Python3 REQUIRED COMPONENTS Interpreter)

add_executable(robot-node-test robot_node_test.cc)
find_path(NLOHMANN_JSON_INCLUDE_DIR nlohmann/json.hpp REQUIRED)
target_include_directories(robot-node-test PRIVATE "${NLOHMANN_JSON_INCLUDE_DIR}")
target_link_libraries(robot-node-test PRIVATE Graph::Core)
add_dependencies(robot-node-test robot_plugins)
set_target_properties(robot-node-test PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

add_executable(robot_plugins_test robot_plugins_test.cc)
target_link_libraries(robot_plugins_test PRIVATE Graph::Core)
add_dependencies(robot_plugins_test robot_plugins)

add_executable(robot_client_cancellation_test robot_client_cancellation_test.cc)
target_link_libraries(robot_client_cancellation_test PRIVATE robot_client::robot_client)
add_test(NAME robot_client_cancellation COMMAND robot_client_cancellation_test)
set_tests_properties(robot_client_cancellation PROPERTIES TIMEOUT 20)

add_executable(robot_command_contract_test robot_command_contract_test.cc)
target_link_libraries(robot_command_contract_test PRIVATE robot_client::robot_client)
if(robot_plugin_test_server STREQUAL "$<TARGET_FILE:robot-manager>")
  add_dependencies(robot_plugins_test robot-manager)
  add_dependencies(robot_command_contract_test robot-manager)
endif()

get_property(node_targets GLOBAL PROPERTY ROBOT_GRAPH_NODE_TARGETS)
foreach(target IN LISTS node_targets)
  list(APPEND node_files $<TARGET_FILE:${target}>)
endforeach()
add_test(NAME robot_plugins_mock
  COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/run_robot_plugins_test.py"
    "${robot_plugin_test_server}" $<TARGET_FILE:robot_plugins_test>
    ${node_files})
add_test(NAME robot_command_contract_mock
  COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/run_robot_plugins_test.py"
    "${robot_plugin_test_server}" $<TARGET_FILE:robot_command_contract_test>)
set_tests_properties(robot_plugins_mock robot_command_contract_mock PROPERTIES TIMEOUT 60)
