if(NOT ROBOT_ENABLE_MOCK)
  message(FATAL_ERROR "ROBOT_BUILD_TESTS requires ROBOT_ENABLE_MOCK=ON")
endif()

add_executable(robot_unit_tests unit/robot_unit_tests.cc)
target_link_libraries(robot_unit_tests PRIVATE robot_core robot_config robot_mock)
target_include_directories(robot_unit_tests PRIVATE
  "${PROJECT_SOURCE_DIR}/src/adapters/mock")
robot_enable_warnings(robot_unit_tests)
add_test(NAME robot_unit_tests COMMAND robot_unit_tests)
set_tests_properties(robot_unit_tests PROPERTIES
  WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")

if(ROBOT_ENABLE_EFORT)
  # 使用真实 SDK 的函数签名和测试替身，检查驱动下发参数及状态转换，无需接入真机。
  foreach(test IN ITEMS efort_motion_tests efort_state_tests)
    add_executable(${test} unit/${test}.cc)
    target_link_libraries(${test} PRIVATE robot_efort)
    target_include_directories(${test} PRIVATE "${PROJECT_SOURCE_DIR}/src/adapters/efort")
    target_include_directories(${test} SYSTEM PRIVATE "${EFORT_SDK_INCLUDE_DIR}")
    robot_enable_warnings(${test})
    add_test(NAME ${test} COMMAND ${test})
  endforeach()
endif()

if(ROBOT_BUILD_APPS AND ROBOT_ENABLE_EFORT)
  add_test(NAME robot_manager_efort_startup COMMAND robot-manager --version)
endif()
