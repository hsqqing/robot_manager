find_package(Protobuf REQUIRED)
find_package(gRPC CONFIG QUIET)
if(TARGET gRPC::grpc++)
  set(plugin_grpc_library gRPC::grpc++)
else()
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(PLUGIN_GRPC REQUIRED IMPORTED_TARGET grpc++)
  set(plugin_grpc_library PkgConfig::PLUGIN_GRPC)
endif()
if(TARGET gRPC::grpc_cpp_plugin)
  set(plugin_grpc_generator "$<TARGET_FILE:gRPC::grpc_cpp_plugin>")
else()
  find_program(plugin_grpc_generator NAMES grpc_cpp_plugin REQUIRED)
endif()

# All node modules use the descriptors compiled into the same client library.
set(generated_dir "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${generated_dir}")
foreach(name common lease robot)
  list(APPEND proto_files "${ROBOT_PLUGIN_PROTO_DIR}/robot/v1/${name}.proto")
  list(APPEND proto_sources "${generated_dir}/robot/v1/${name}.pb.cc")
  list(APPEND proto_headers "${generated_dir}/robot/v1/${name}.pb.h")
endforeach()
set(grpc_output "${generated_dir}/robot/v1/robot.grpc.pb")
set(proto_imports "--proto_path=${ROBOT_PLUGIN_PROTO_DIR}")
foreach(path IN LISTS Protobuf_INCLUDE_DIRS)
  list(APPEND proto_imports "--proto_path=${path}")
endforeach()
add_custom_command(
  OUTPUT ${proto_sources} ${proto_headers} "${grpc_output}.cc" "${grpc_output}.h"
  COMMAND protobuf::protoc ${proto_imports} "--cpp_out=${generated_dir}" ${proto_files}
  COMMAND protobuf::protoc ${proto_imports}
          "--grpc_out=${generated_dir}" "--plugin=protoc-gen-grpc=${plugin_grpc_generator}"
          "${ROBOT_PLUGIN_PROTO_DIR}/robot/v1/robot.proto"
  DEPENDS ${proto_files}
  VERBATIM)

add_library(robot_client SHARED
  ${proto_sources} "${grpc_output}.cc"
  src/grpc_pool.cc
  src/robot_client.cc
  src/robot_admin_client.cc
  src/robot_lease.cc
  src/robot_session.cc)
add_library(robot_client::robot_client ALIAS robot_client)
target_include_directories(robot_client PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/include" "${generated_dir}")
target_link_libraries(robot_client PUBLIC protobuf::libprotobuf ${plugin_grpc_library} Threads::Threads)
target_compile_options(robot_client PRIVATE -Wall -Wextra -Wpedantic)
set_target_properties(robot_client PROPERTIES
  LIBRARY_OUTPUT_DIRECTORY "${HF_NODE_PACKAGE_DIR}/robot/lib")
hf_install_runtime(robot_client "${HF_INSTALL_NODE_LIBDIR}")
