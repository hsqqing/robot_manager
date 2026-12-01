add_subdirectory(client)
add_subdirectory(sdk)

add_library(robot_runtime SHARED robot_runtime.cc)
target_link_libraries(robot_runtime PRIVATE Graph::ABI
  robot_client::robot_client)
target_include_directories(robot_runtime PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/sdk/include" "${CMAKE_CURRENT_SOURCE_DIR}/sdk/nodes")
target_compile_options(robot_runtime PRIVATE -Wall -Wextra -Wpedantic)
set_target_properties(robot_runtime PROPERTIES OUTPUT_NAME "robot_runtime"
  LIBRARY_OUTPUT_DIRECTORY "${HF_NODE_PACKAGE_DIR}/robot/lib")
hf_install_runtime(robot_runtime "${HF_INSTALL_NODE_LIBDIR}")
