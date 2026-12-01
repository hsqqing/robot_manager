set(HF_NODE_PACKAGE_DIR "${CMAKE_BINARY_DIR}/nodes")
set(HF_INSTALL_NODE_DIR "${CMAKE_INSTALL_LIBDIR}/hf_robot/nodes")
set(HF_INSTALL_NODE_LIBDIR "${HF_INSTALL_NODE_DIR}/robot/lib")

function(hf_install_runtime target destination)
  file(RELATIVE_PATH lib_relative "${CMAKE_INSTALL_PREFIX}/${destination}"
       "${CMAKE_INSTALL_PREFIX}/${HF_INSTALL_NODE_LIBDIR}")
  set_target_properties(${target} PROPERTIES
    BUILD_RPATH_USE_ORIGIN TRUE INSTALL_RPATH "$ORIGIN/${lib_relative}")
  install(TARGETS ${target} LIBRARY DESTINATION "${destination}" COMPONENT Runtime)
endfunction()

function(hf_add_robot_node name node node_header source)
  set(manifest_path "${CMAKE_CURRENT_SOURCE_DIR}/manifest.json")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${manifest_path}")
  file(READ "${manifest_path}" manifest)
  string(JSON manifest_name GET "${manifest}" name)
  string(JSON node_version GET "${manifest}" version)
  if(NOT manifest_name STREQUAL name OR NOT node_version MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
    message(FATAL_ERROR "Invalid name/version in ${manifest_path}")
  endif()
  configure_file("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/robot_node.cc.in"
    "${CMAKE_CURRENT_BINARY_DIR}/plugin.cc" @ONLY)
  add_library(node_${name} MODULE "${CMAKE_CURRENT_BINARY_DIR}/plugin.cc")
  set_property(GLOBAL APPEND PROPERTY ROBOT_GRAPH_NODE_TARGETS node_${name})
  target_include_directories(node_${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
  target_link_libraries(node_${name} PRIVATE robot_node_support robot_runtime)
  target_compile_options(node_${name} PRIVATE -Wall -Wextra -Wpedantic)
  hf_install_runtime(node_${name} "${HF_INSTALL_NODE_DIR}/robot/${name}/${node_version}")
  install(FILES "${manifest_path}"
    DESTINATION "${HF_INSTALL_NODE_DIR}/robot/${name}/${node_version}" COMPONENT Runtime)
  set_target_properties(node_${name} PROPERTIES PREFIX "" OUTPUT_NAME "${name}"
    LIBRARY_OUTPUT_DIRECTORY "${HF_NODE_PACKAGE_DIR}/robot/${name}/${node_version}")
  configure_file("${manifest_path}"
    "${HF_NODE_PACKAGE_DIR}/robot/${name}/${node_version}/manifest.json" COPYONLY)
endfunction()

function(hf_add_robot_command name command)
  hf_add_robot_node("${name}"
    "hf_nodes::RobotCommandNode<hf_nodes::Command::${command}>"
    "command_node.h" false)
endfunction()
