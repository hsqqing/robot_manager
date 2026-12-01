#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

#include <grpcpp/grpcpp.h>

#include "robot/v1/robot.grpc.pb.h"

namespace {
namespace api = robot::v1;
using Stub = api::RobotControlService::Stub;
using Code = grpc::StatusCode;

void Verify(const std::string& endpoint, const std::string& robot_id) {
  auto stub = api::RobotControlService::NewStub(
      grpc::CreateChannel(endpoint, grpc::InsecureChannelCredentials()));
  auto call = [&](auto method, const auto& request, auto* reply,
                  Code expected = Code::OK) {
    grpc::ClientContext ctx;
    ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(3));
    const auto status = (stub.get()->*method)(&ctx, request, reply);
    if (status.error_code() != expected) {
      throw std::runtime_error(request.GetTypeName() + ": expected code " +
          std::to_string(expected) + ", got " +
          std::to_string(status.error_code()) + " " + status.error_message());
    }
  };

  api::AcquireControlLeaseRequest acquire;
  acquire.set_robot_id(robot_id);
  acquire.set_client_id("contract-test");
  api::ControlLease lease;
  call(&Stub::AcquireControlLease, acquire, &lease);
  api::QueryLeaseRequest query;
  query.set_robot_id(robot_id);
  query.set_client_id(acquire.client_id());
  query.set_lease_id(lease.lease_id());
  api::ControlLease queried;
  call(&Stub::QueryLease, query, &queried);
  if (!lease.has_expires_at() || !queried.has_expires_at() ||
      queried.expires_at().seconds() != lease.expires_at().seconds() ||
      queried.expires_at().nanos() != lease.expires_at().nanos()) {
    throw std::runtime_error("querying a lease changed its expiry");
  }
  query.set_client_id("different-client");
  call(&Stub::QueryLease, query, &queried, Code::PERMISSION_DENIED);

  api::CommandContext context;
  context.set_robot_id(robot_id);
  context.set_client_id(acquire.client_id());
  context.set_lease_id(lease.lease_id());
  context.set_idempotency_key("acquire-control");
  api::CommandAccepted first, retry;
  call(&Stub::AcquireApiControl, context, &first);
  call(&Stub::AcquireApiControl, context, &retry);
  if (first.command_id() == 0 || first.command_id() != retry.command_id()) {
    throw std::runtime_error("retrying an action created a second command");
  }
  call(&Stub::ReleaseApiControl, context, &retry, Code::ALREADY_EXISTS);

  api::GetCommandRequest lookup;
  lookup.set_robot_id(robot_id);
  lookup.set_command_id(first.command_id());
  api::Command command;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  for (;;) {
    call(&Stub::GetCommand, lookup, &command);
    if (command.state() != api::COMMAND_STATE_QUEUED &&
        command.state() != api::COMMAND_STATE_RUNNING) {
      break;
    }
    if (command.has_result()) {
      throw std::runtime_error("unfinished command returned an execution result");
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      throw std::runtime_error("timed out waiting for API control");
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  if (command.state() != api::COMMAND_STATE_SUCCEEDED || !command.has_result() ||
      command.result().code() != Code::OK) {
    throw std::runtime_error("completed command did not return its structured result");
  }

  api::JogRequest jog;
  context.set_idempotency_key("jog");
  *jog.mutable_context() = context;
  jog.set_frame(api::JOG_FRAME_JOINT);
  jog.set_axis(1);
  jog.set_direction(0);
  jog.set_start(true);
  call(&Stub::Jog, jog, &retry, Code::INVALID_ARGUMENT);
  jog.set_direction(1);
  jog.set_frame(static_cast<api::JogFrame>(99));
  call(&Stub::Jog, jog, &retry, Code::INVALID_ARGUMENT);

  api::StopRequest stop;
  context.set_idempotency_key("stop");
  *stop.mutable_context() = context;
  stop.set_mode(static_cast<api::StopMode>(99));
  call(&Stub::Stop, stop, &retry, Code::INVALID_ARGUMENT);

  api::MoveJRequest joint;
  context.set_idempotency_key("joint");
  *joint.mutable_context() = context;
  for (int i = 0; i < 6; ++i) {
    joint.mutable_target()->mutable_position()->add_degrees(0.0);
  }
  call(&Stub::MoveJ, joint, &retry, Code::INVALID_ARGUMENT);

  api::MoveCRequest circle;
  context.set_idempotency_key("circle");
  *circle.mutable_context() = context;
  circle.mutable_profile()->set_speed_mm_per_second(10);
  circle.mutable_via()->mutable_pose()->set_x_mm(1.0);
  circle.mutable_end()->mutable_pose()->set_x_mm(2.0);
  circle.mutable_end()->set_tool_name("different-tool");
  call(&Stub::MoveC, circle, &retry, Code::INVALID_ARGUMENT);
  circle.mutable_end()->clear_tool_name();
  circle.mutable_end()->set_work_object_name("different-work-object");
  call(&Stub::MoveC, circle, &retry, Code::INVALID_ARGUMENT);
}
}  // namespace

int main(int argc, char** argv) {
  if (argc != 3) return 2;
  try {
    Verify(argv[1], argv[2]);
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
