# The generated protobuf/gRPC library is the compiled form of the api/proto
# contract, so it is defined here where every app links it, instead of inside
# a single app's transport directory.
set(ROBOT_PROTO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/proto")
set(ROBOT_PROTO_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${ROBOT_PROTO_GENERATED_DIR}")
foreach(name common lease robot)
  list(APPEND ROBOT_PROTO_FILES "${ROBOT_PROTO_ROOT}/robot/v1/${name}.proto")
  list(APPEND ROBOT_PROTO_SOURCES "${ROBOT_PROTO_GENERATED_DIR}/robot/v1/${name}.pb.cc")
  list(APPEND ROBOT_PROTO_HEADERS "${ROBOT_PROTO_GENERATED_DIR}/robot/v1/${name}.pb.h")
endforeach()
set(ROBOT_GRPC_OUTPUT "${ROBOT_PROTO_GENERATED_DIR}/robot/v1/robot.grpc.pb")

add_custom_command(
  OUTPUT ${ROBOT_PROTO_SOURCES} ${ROBOT_PROTO_HEADERS}
         "${ROBOT_GRPC_OUTPUT}.cc" "${ROBOT_GRPC_OUTPUT}.h"
  COMMAND protobuf::protoc "--proto_path=${ROBOT_PROTO_ROOT}"
          "--cpp_out=${ROBOT_PROTO_GENERATED_DIR}" ${ROBOT_PROTO_FILES}
  COMMAND protobuf::protoc "--proto_path=${ROBOT_PROTO_ROOT}"
          "--grpc_out=${ROBOT_PROTO_GENERATED_DIR}"
          "--plugin=protoc-gen-grpc=$<TARGET_FILE:gRPC::grpc_cpp_plugin>"
          "${ROBOT_PROTO_ROOT}/robot/v1/robot.proto"
  DEPENDS ${ROBOT_PROTO_FILES}
  VERBATIM)

add_library(robot_proto ${ROBOT_PROTO_SOURCES} "${ROBOT_GRPC_OUTPUT}.cc")
target_include_directories(robot_proto PUBLIC "${ROBOT_PROTO_GENERATED_DIR}")
target_link_libraries(robot_proto PUBLIC protobuf::libprotobuf gRPC::grpc++)
