// gRPC 适配器：将协议请求映射到 RobotService，并处理 TLS 与停机。
#include "robot_manager/transport/grpc_server.h"

#include <grpcpp/grpcpp.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "robot/v1/robot.grpc.pb.h"

namespace robot {
namespace {

StatusOr<std::string> ReadFile(const std::string& path) {
  // 证书文件在启动阶段一次性读入内存；读取失败直接阻止服务启动，
  // 避免服务器以“看似启动、实际无法建立安全连接”的状态运行。
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    return Status(StatusCode::kNotFound,
                  "unable to read gRPC credential file: " + path);
  }
  return std::string(std::istreambuf_iterator<char>(file),
                     std::istreambuf_iterator<char>());
}

bool IsLoopbackListenAddress(const std::string& address) {
  // 明文 gRPC 只允许绑定本机回环地址，防止开发配置意外暴露到生产网络。
  return address.rfind("127.", 0) == 0 || address.rfind("localhost:", 0) == 0 ||
         address.rfind("[::1]:", 0) == 0 || address.rfind("unix:", 0) == 0;
}

::grpc::Status ToGrpcStatus(const Status& status) {
  // 领域层使用自己的 StatusCode；在传输边界统一映射为 gRPC 标准状态码。
  if (status.ok()) {
    return ::grpc::Status::OK;
  }
  ::grpc::StatusCode code = ::grpc::StatusCode::INTERNAL;
  switch (status.code()) {
    case StatusCode::kOk:
      code = ::grpc::StatusCode::OK;
      break;
    case StatusCode::kInvalidArgument:
      code = ::grpc::StatusCode::INVALID_ARGUMENT;
      break;
    case StatusCode::kFailedPrecondition:
    case StatusCode::kControllerFault:
      code = ::grpc::StatusCode::FAILED_PRECONDITION;
      break;
    case StatusCode::kPermissionDenied:
      code = ::grpc::StatusCode::PERMISSION_DENIED;
      break;
    case StatusCode::kNotFound:
      code = ::grpc::StatusCode::NOT_FOUND;
      break;
    case StatusCode::kAlreadyExists:
      code = ::grpc::StatusCode::ALREADY_EXISTS;
      break;
    case StatusCode::kResourceExhausted:
      code = ::grpc::StatusCode::RESOURCE_EXHAUSTED;
      break;
    case StatusCode::kUnavailable:
      code = ::grpc::StatusCode::UNAVAILABLE;
      break;
    case StatusCode::kDeadlineExceeded:
      code = ::grpc::StatusCode::DEADLINE_EXCEEDED;
      break;
    case StatusCode::kInternal:
      code = ::grpc::StatusCode::INTERNAL;
      break;
  }
  std::ostringstream message;
  message << status;
  return ::grpc::Status(code, message.str());
}

robot::v1::CommandState ToProtoCommandState(CommandState state) {
  switch (state) {
    case CommandState::kQueued:
      return robot::v1::COMMAND_STATE_QUEUED;
    case CommandState::kRunning:
      return robot::v1::COMMAND_STATE_RUNNING;
    case CommandState::kSucceeded:
      return robot::v1::COMMAND_STATE_SUCCEEDED;
    case CommandState::kFailed:
      return robot::v1::COMMAND_STATE_FAILED;
    case CommandState::kCancelled:
      return robot::v1::COMMAND_STATE_CANCELLED;
    case CommandState::kTimedOut:
      return robot::v1::COMMAND_STATE_TIMED_OUT;
    case CommandState::kStopped:
      return robot::v1::COMMAND_STATE_STOPPED;
  }
  return robot::v1::COMMAND_STATE_UNSPECIFIED;
}

void PopulateCommandResult(const CommandRecord& record,
                           robot::v1::Command* response) {
  ::grpc::StatusCode fallback = ::grpc::StatusCode::OK;
  switch (record.state) {
    case CommandState::kQueued:
    case CommandState::kRunning:
      return;
    case CommandState::kSucceeded:
      break;
    case CommandState::kCancelled:
    case CommandState::kStopped:
      fallback = ::grpc::StatusCode::CANCELLED;
      break;
    case CommandState::kTimedOut:
      fallback = ::grpc::StatusCode::DEADLINE_EXCEEDED;
      break;
    case CommandState::kFailed:
      fallback = ::grpc::StatusCode::INTERNAL;
      break;
  }
  auto* result = response->mutable_result();
  const auto status = ToGrpcStatus(record.result);
  result->set_code(status.ok() ? fallback : status.error_code());
  result->set_message(status.ok() ? record.result.message() : status.error_message());
  result->set_vendor_code(record.result.vendor_code());
}

robot::v1::LifecycleState ToProtoLifecycleState(RobotLifecycleState state) {
  switch (state) {
    case RobotLifecycleState::kDisconnected:
      return robot::v1::LIFECYCLE_STATE_DISCONNECTED;
    case RobotLifecycleState::kConnecting:
      return robot::v1::LIFECYCLE_STATE_CONNECTING;
    case RobotLifecycleState::kStandby:
      return robot::v1::LIFECYCLE_STATE_STANDBY;
    case RobotLifecycleState::kReady:
      return robot::v1::LIFECYCLE_STATE_READY;
    case RobotLifecycleState::kExecuting:
      return robot::v1::LIFECYCLE_STATE_EXECUTING;
    case RobotLifecycleState::kPaused:
      return robot::v1::LIFECYCLE_STATE_PAUSED;
    case RobotLifecycleState::kFault:
      return robot::v1::LIFECYCLE_STATE_FAULT;
    case RobotLifecycleState::kEmergencyStop:
      return robot::v1::LIFECYCLE_STATE_EMERGENCY_STOP;
    case RobotLifecycleState::kUnknown:
      return robot::v1::LIFECYCLE_STATE_UNKNOWN;
  }
  return robot::v1::LIFECYCLE_STATE_UNKNOWN;
}

robot::v1::ControllerMode ToProtoControllerMode(ControllerMode mode) {
  switch (mode) {
    case ControllerMode::kManual:
      return robot::v1::CONTROLLER_MODE_MANUAL;
    case ControllerMode::kManualFast:
      return robot::v1::CONTROLLER_MODE_MANUAL_FAST;
    case ControllerMode::kAutomatic:
      return robot::v1::CONTROLLER_MODE_AUTOMATIC;
    case ControllerMode::kUnknown:
      return robot::v1::CONTROLLER_MODE_UNKNOWN;
  }
  return robot::v1::CONTROLLER_MODE_UNKNOWN;
}

CartesianPose FromProtoPose(const robot::v1::CartesianPose& pose) {
  return {pose.x_mm(),          pose.y_mm(),         pose.z_mm(),
          pose.a_deg(),         pose.b_deg(),        pose.c_deg(),
          pose.configuration(), pose.joint_1_turn(), pose.joint_4_turn(),
          pose.joint_6_turn()};
}

void PopulatePose(const CartesianPose& source,
                  robot::v1::CartesianPose* destination) {
  destination->set_x_mm(source.x_mm);
  destination->set_y_mm(source.y_mm);
  destination->set_z_mm(source.z_mm);
  destination->set_a_deg(source.a_deg);
  destination->set_b_deg(source.b_deg);
  destination->set_c_deg(source.c_deg);
  destination->set_configuration(source.configuration);
  destination->set_joint_1_turn(source.joint_1_turn);
  destination->set_joint_4_turn(source.joint_4_turn);
  destination->set_joint_6_turn(source.joint_6_turn);
}

void PopulateTimestamp(std::chrono::system_clock::time_point time,
                       google::protobuf::Timestamp* destination) {
  const auto seconds = std::chrono::floor<std::chrono::seconds>(time);
  const auto nanos =
      std::chrono::duration_cast<std::chrono::nanoseconds>(time - seconds);
  destination->set_seconds(seconds.time_since_epoch().count());
  destination->set_nanos(static_cast<std::int32_t>(nanos.count()));
}

void PopulateState(const std::string& robot_id, const RobotSnapshot& source,
                   robot::v1::RobotState* destination) {
  // 将内部不可变状态快照复制为 protobuf。steady_clock 只适合计算年龄，
  // 因此 observed_at 还要换算为 wall-clock Timestamp 供客户端展示。
  destination->set_robot_id(robot_id);
  destination->set_sequence(source.sequence);
  destination->set_lifecycle(ToProtoLifecycleState(source.lifecycle));
  destination->set_connected(source.connected);
  destination->set_api_control(source.api_control);
  destination->set_servo_on(source.servo_on);
  destination->set_emergency_stop(source.emergency_stop);
  destination->set_alarm_active(source.alarm_active);
  destination->set_moving(source.moving);
  destination->set_paused(source.paused);
  destination->set_program_running(source.program_running);
  destination->set_controller_mode(
      ToProtoControllerMode(source.controller_mode));
  const auto steady_now = std::chrono::steady_clock::now();
  std::uint64_t state_age_ms = 0;
  if (source.observed_at != std::chrono::steady_clock::time_point{} &&
      source.observed_at <= steady_now) {
    const auto age = std::chrono::duration_cast<std::chrono::milliseconds>(
        steady_now - source.observed_at);
    state_age_ms = static_cast<std::uint64_t>(age.count());
  }
  destination->set_state_age_ms(state_age_ms);
  destination->set_state_stale(source.lifecycle ==
                               RobotLifecycleState::kUnknown);
  destination->set_speed_ratio(source.speed_ratio);
  destination->set_tcp_speed_mm_per_second(source.tcp_speed_mm_per_second);
  destination->set_controller_model(source.controller_model);
  destination->set_active_tool(source.active_tool);
  destination->set_active_work_object(source.active_work_object);
  for (double joint : source.joints.degrees) {
    destination->mutable_joints()->add_degrees(joint);
  }
  PopulatePose(source.tcp_pose, destination->mutable_tcp_pose());

  const auto timestamp_now = std::chrono::steady_clock::now();
  auto observed_at = std::chrono::system_clock::now();
  if (source.observed_at != std::chrono::steady_clock::time_point{} &&
      source.observed_at <= timestamp_now) {
    observed_at -=
        std::chrono::duration_cast<std::chrono::system_clock::duration>(
            timestamp_now - source.observed_at);
  }
  PopulateTimestamp(observed_at, destination->mutable_observed_at());
}

const v1::CommandContext& GetCommandContext(const v1::CommandContext& context) {
  return context;
}

template <typename Request>
const v1::CommandContext& GetCommandContext(const Request& request) {
  return request.context();
}

Status ReadPayload(const v1::CommandContext&, CommandPayload&) {
  return Status::Ok();
}

Status ReadPayload(const v1::MoveJRequest& request, CommandPayload& payload) {
  const auto& target = request.target();
  if (target.position().degrees().empty() || !request.has_profile()) {
    return Status(StatusCode::kInvalidArgument,
                  "MoveJ requires joint coordinates and a motion profile");
  }
  const auto& degrees = target.position().degrees();
  MoveJPayload move;
  move.target.position.degrees.assign(degrees.begin(), degrees.end());
  move.target.tool_name = target.tool_name();
  move.target.work_object_name = target.work_object_name();
  move.profile = {request.profile().speed_percent(), request.profile().blend()};
  payload = std::move(move);
  return Status::Ok();
}

CartesianMotionProfile FromProtoProfile(
    const v1::CartesianMotionProfile& profile) {
  return {profile.speed_mm_per_second(), profile.blend_mm()};
}

Status ReadPayload(const v1::MoveLRequest& request, CommandPayload& payload) {
  const auto& target = request.target();
  if (!target.has_pose() || !request.has_profile()) {
    return Status(StatusCode::kInvalidArgument,
                  "MoveL requires a Cartesian target and motion profile");
  }
  payload = MoveLPayload{{FromProtoPose(target.pose()), target.tool_name(),
                          target.work_object_name()},
                         FromProtoProfile(request.profile())};
  return Status::Ok();
}

Status ReadPayload(const v1::MoveCRequest& request, CommandPayload& payload) {
  const auto& via = request.via();
  const auto& end = request.end();
  if (!via.has_pose() || !end.has_pose() || !request.has_profile()) {
    return Status(StatusCode::kInvalidArgument,
                  "MoveC requires via and end poses and a motion profile");
  }
  if (via.tool_name() != end.tool_name() ||
      via.work_object_name() != end.work_object_name()) {
    return Status(StatusCode::kInvalidArgument,
                  "MoveC via and end must use the same tool and work object");
  }
  payload = MoveCPayload{{FromProtoPose(via.pose()), FromProtoPose(end.pose()),
                          end.tool_name(), end.work_object_name()},
                         FromProtoProfile(request.profile())};
  return Status::Ok();
}

Status ReadPayload(const v1::StopRequest& request, CommandPayload& payload) {
  StopMode mode;
  switch (request.mode()) {
    case v1::STOP_MODE_UNSPECIFIED:
    case v1::STOP_MODE_CONTROLLED:
      mode = StopMode::kControlled;
      break;
    case v1::STOP_MODE_QUICK:
      mode = StopMode::kQuick;
      break;
    case v1::STOP_MODE_POWER_OFF_REQUEST:
      mode = StopMode::kPowerOffRequest;
      break;
    default:
      return Status(StatusCode::kInvalidArgument, "stop mode is invalid");
  }
  payload = StopPayload{mode};
  return Status::Ok();
}

Status ReadPayload(const v1::JogRequest& request, CommandPayload& payload) {
  JogFrame frame;
  switch (request.frame()) {
    case v1::JOG_FRAME_UNSPECIFIED:
    case v1::JOG_FRAME_JOINT:
      frame = JogFrame::kJoint;
      break;
    case v1::JOG_FRAME_ROBOT:
      frame = JogFrame::kRobot;
      break;
    case v1::JOG_FRAME_TOOL:
      frame = JogFrame::kTool;
      break;
    case v1::JOG_FRAME_USER:
      frame = JogFrame::kUser;
      break;
    case v1::JOG_FRAME_WORLD:
      frame = JogFrame::kWorld;
      break;
    default:
      return Status(StatusCode::kInvalidArgument, "jog frame is invalid");
  }
  if (request.direction() != -1 && request.direction() != 1) {
    return Status(StatusCode::kInvalidArgument, "jog direction must be -1 or 1");
  }
  payload = JogCommand{frame, request.axis(),
                       static_cast<JogDirection>(request.direction()),
                       request.start()};
  return Status::Ok();
}

Status ReadPayload(const v1::SetSpeedRequest& request, CommandPayload& payload) {
  payload = SpeedPayload{request.ratio()};
  return Status::Ok();
}

Status ReadPayload(const v1::WriteDORequest& request, CommandPayload& payload) {
  payload = DigitalOutputPayload{request.index(), request.value()};
  return Status::Ok();
}

Status ReadPayload(const v1::LoadProgramRequest& request,
                   CommandPayload& payload) {
  payload = ProgramPayload{request.name()};
  return Status::Ok();
}

class RobotControlEndpoint final
    : public robot::v1::RobotControlService::Service {
 public:
  RobotControlEndpoint(std::string robot_id, RobotService* service,
                       std::vector<std::string> allowed_client_common_names)
      : robot_id_(std::move(robot_id)),
        service_(service),
        allowed_client_common_names_(std::move(allowed_client_common_names)) {}

  ::grpc::Status AcquireControlLease(
      ::grpc::ServerContext* context,
      const robot::v1::AcquireControlLeaseRequest* request,
      robot::v1::ControlLease* response) override {
    // 每个 RPC 都先做客户端证书鉴权，再确认 robot_id 属于本实例。
    const ::grpc::Status status =
        ValidateRequest(*context, request->robot_id());
    if (!status.ok()) {
      return status;
    }
    StatusOr<ControlLease> lease =
        service_->AcquireControlLease(request->client_id());
    if (!lease.ok()) {
      return ToGrpcStatus(lease.status());
    }
    PopulateLease(lease.value(), response);
    return ::grpc::Status::OK;
  }

  ::grpc::Status RenewControlLease(
      ::grpc::ServerContext* context,
      const robot::v1::RenewControlLeaseRequest* request,
      robot::v1::ControlLease* response) override {
    const ::grpc::Status status =
        ValidateRequest(*context, request->robot_id());
    if (!status.ok()) {
      return status;
    }
    StatusOr<ControlLease> lease =
        service_->RenewControlLease(request->lease_id(), request->client_id());
    if (!lease.ok()) {
      return ToGrpcStatus(lease.status());
    }
    PopulateLease(lease.value(), response);
    return ::grpc::Status::OK;
  }

  ::grpc::Status QueryLease(::grpc::ServerContext* context,
                            const robot::v1::QueryLeaseRequest* request,
                            robot::v1::ControlLease* response) override {
    const auto status = ValidateRequest(*context, request->robot_id());
    if (!status.ok()) {
      return status;
    }
    const auto lease =
        service_->QueryControlLease(request->lease_id(), request->client_id());
    if (!lease.ok()) {
      return ToGrpcStatus(lease.status());
    }
    PopulateLease(lease.value(), response);
    return ::grpc::Status::OK;
  }

  ::grpc::Status ReleaseControlLease(
      ::grpc::ServerContext* context,
      const robot::v1::ReleaseControlLeaseRequest* request,
      google::protobuf::Empty*) override {
    const ::grpc::Status status =
        ValidateRequest(*context, request->robot_id());
    if (!status.ok()) {
      return status;
    }
    return ToGrpcStatus(service_->ReleaseControlLease(request->lease_id(),
                                                      request->client_id()));
  }

  ::grpc::Status MoveJ(
      ::grpc::ServerContext* context, const v1::MoveJRequest* request,
      v1::CommandAccepted* response) override {
    return Submit(*context, *request, CommandType::kMoveJ, response);
  }

  ::grpc::Status MoveL(
      ::grpc::ServerContext* context, const v1::MoveLRequest* request,
      v1::CommandAccepted* response) override {
    return Submit(*context, *request, CommandType::kMoveL, response);
  }

  ::grpc::Status MoveC(
      ::grpc::ServerContext* context, const v1::MoveCRequest* request,
      v1::CommandAccepted* response) override {
    return Submit(*context, *request, CommandType::kMoveC, response);
  }

  ::grpc::Status Hold(
      ::grpc::ServerContext* context, const v1::CommandContext* request,
      v1::CommandAccepted* response) override {
    return Submit(*context, *request, CommandType::kHold, response);
  }

  ::grpc::Status Resume(
      ::grpc::ServerContext* context, const v1::CommandContext* request,
      v1::CommandAccepted* response) override {
    return Submit(*context, *request, CommandType::kResume, response);
  }

  ::grpc::Status Stop(
      ::grpc::ServerContext* context, const v1::StopRequest* request,
      v1::CommandAccepted* response) override {
    return Submit(*context, *request, CommandType::kStop, response);
  }

  ::grpc::Status Jog(
      ::grpc::ServerContext* context, const v1::JogRequest* request,
      v1::CommandAccepted* response) override {
    return Submit(*context, *request, CommandType::kJog, response);
  }

  ::grpc::Status SetSpeed(
      ::grpc::ServerContext* context, const v1::SetSpeedRequest* request,
      v1::CommandAccepted* response) override {
    return Submit(*context, *request, CommandType::kSetGlobalSpeed, response);
  }

  ::grpc::Status ClearFault(
      ::grpc::ServerContext* context, const v1::CommandContext* request,
      v1::CommandAccepted* response) override {
    return Submit(*context, *request, CommandType::kClearFault, response);
  }

  ::grpc::Status WriteDO(
      ::grpc::ServerContext* context, const v1::WriteDORequest* request,
      v1::CommandAccepted* response) override {
    return Submit(*context, *request, CommandType::kWriteDigitalOutput, response);
  }

  ::grpc::Status LoadProgram(
      ::grpc::ServerContext* context, const v1::LoadProgramRequest* request,
      v1::CommandAccepted* response) override {
    return Submit(*context, *request, CommandType::kLoadProgram, response);
  }

  ::grpc::Status StartProgram(
      ::grpc::ServerContext* context, const v1::CommandContext* request,
      v1::CommandAccepted* response) override {
    return Submit(*context, *request, CommandType::kStartProgram, response);
  }

  ::grpc::Status StopProgram(
      ::grpc::ServerContext* context, const v1::CommandContext* request,
      v1::CommandAccepted* response) override {
    return Submit(*context, *request, CommandType::kStopProgram, response);
  }

  ::grpc::Status AcquireApiControl(
      ::grpc::ServerContext* context, const v1::CommandContext* request,
      v1::CommandAccepted* response) override {
    return Submit(*context, *request, CommandType::kAcquireControl, response);
  }

  ::grpc::Status ReleaseApiControl(
      ::grpc::ServerContext* context, const v1::CommandContext* request,
      v1::CommandAccepted* response) override {
    return Submit(*context, *request, CommandType::kReleaseControl, response);
  }

  ::grpc::Status PowerOn(
      ::grpc::ServerContext* context, const v1::CommandContext* request,
      v1::CommandAccepted* response) override {
    return Submit(*context, *request, CommandType::kPowerOn, response);
  }

  ::grpc::Status PowerOff(
      ::grpc::ServerContext* context, const v1::CommandContext* request,
      v1::CommandAccepted* response) override {
    return Submit(*context, *request, CommandType::kPowerOff, response);
  }

  ::grpc::Status GetCommand(::grpc::ServerContext* context,
                            const robot::v1::GetCommandRequest* request,
                            robot::v1::Command* response) override {
    const ::grpc::Status status =
        ValidateRequest(*context, request->robot_id());
    if (!status.ok()) {
      return status;
    }
    const StatusOr<CommandRecord> command =
        service_->GetCommand(request->command_id());
    if (!command.ok()) {
      return ToGrpcStatus(command.status());
    }
    response->set_command_id(command.value().id);
    response->set_state(ToProtoCommandState(command.value().state));
    PopulateCommandResult(command.value(), response);
    return ::grpc::Status::OK;
  }

  ::grpc::Status GetState(::grpc::ServerContext* context,
                          const robot::v1::GetStateRequest* request,
                          robot::v1::RobotState* response) override {
    const ::grpc::Status status =
        ValidateRequest(*context, request->robot_id());
    if (!status.ok()) {
      return status;
    }
    PopulateState(robot_id_, service_->GetState(), response);
    return ::grpc::Status::OK;
  }

  ::grpc::Status StreamState(
      ::grpc::ServerContext* context,
      const robot::v1::StreamStateRequest* request,
      ::grpc::ServerWriter<robot::v1::RobotState>* writer) override {
    const ::grpc::Status status =
        ValidateRequest(*context, request->robot_id());
    if (!status.ok()) {
      return status;
    }
    // 服务端流按客户端要求推送状态，限制在 1~50Hz，避免单个客户端
    // 过度占用 CPU/网络；客户端断开后 IsCancelled() 使循环退出。
    const std::uint32_t rate =
        request->maximum_rate_hz() == 0
            ? 20U
            : std::clamp(request->maximum_rate_hz(), 1U, 50U);
    const auto interval = std::chrono::milliseconds(1000 / rate);
    while (!context->IsCancelled()) {
      robot::v1::RobotState state;
      PopulateState(robot_id_, service_->GetState(), &state);
      if (!writer->Write(state)) {
        break;
      }
      std::this_thread::sleep_for(interval);
    }
    return ::grpc::Status::OK;
  }

  ::grpc::Status ReadAlarms(::grpc::ServerContext* context,
                            const robot::v1::GetStateRequest* request,
                            robot::v1::AlarmList* response) override {
    const ::grpc::Status status =
        ValidateRequest(*context, request->robot_id());
    if (!status.ok()) {
      return status;
    }
    const StatusOr<std::vector<Alarm>> alarms = service_->ReadAlarms();
    if (!alarms.ok()) {
      return ToGrpcStatus(alarms.status());
    }
    for (const Alarm& alarm : alarms.value()) {
      robot::v1::Alarm* destination = response->add_alarms();
      destination->set_code(alarm.code);
      destination->set_severity(alarm.severity);
      destination->set_occurred_at(alarm.occurred_at);
      destination->set_message(alarm.message);
    }
    return ::grpc::Status::OK;
  }

  ::grpc::Status ReadDigitalInput(
      ::grpc::ServerContext* context,
      const robot::v1::ReadDigitalIoRequest* request,
      robot::v1::DigitalIoValue* response) override {
    const ::grpc::Status status =
        ValidateRequest(*context, request->robot_id());
    if (!status.ok()) {
      return status;
    }
    const StatusOr<bool> value = service_->ReadDigitalInput(request->index());
    if (!value.ok()) {
      return ToGrpcStatus(value.status());
    }
    response->set_index(request->index());
    response->set_value(value.value());
    return ::grpc::Status::OK;
  }

  ::grpc::Status ReadDigitalOutput(
      ::grpc::ServerContext* context,
      const robot::v1::ReadDigitalIoRequest* request,
      robot::v1::DigitalIoValue* response) override {
    const ::grpc::Status status =
        ValidateRequest(*context, request->robot_id());
    if (!status.ok()) {
      return status;
    }
    const StatusOr<bool> value = service_->ReadDigitalOutput(request->index());
    if (!value.ok()) {
      return ToGrpcStatus(value.status());
    }
    response->set_index(request->index());
    response->set_value(value.value());
    return ::grpc::Status::OK;
  }

 private:
  template <typename Request>
  ::grpc::Status Submit(const ::grpc::ServerContext& context,
                        const Request& request, CommandType type,
                        v1::CommandAccepted* response) {
    const v1::CommandContext& fields = GetCommandContext(request);
    const auto auth = ValidateRequest(context, fields.robot_id());
    if (!auth.ok()) return auth;
    constexpr auto max_timeout = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::duration::max());
    if (fields.timeout_ms() < 0 || fields.timeout_ms() > max_timeout.count()) {
      return ::grpc::Status(::grpc::StatusCode::INVALID_ARGUMENT,
                            "command timeout is out of range");
    }

    CommandRequest command;
    command.type = type;
    command.client_id = fields.client_id();
    command.lease_id = fields.lease_id();
    command.idempotency_key = fields.idempotency_key();
    if (fields.timeout_ms() > 0) {
      command.timeout = std::chrono::milliseconds(fields.timeout_ms());
    }
    const Status status = ReadPayload(request, command.payload);
    if (!status.ok()) return ToGrpcStatus(status);

    // CommandExecutor validates site limits and queues the command for its
    // single writer. RPC handlers do not call the driver directly.
    const auto command_id = service_->Submit(std::move(command));
    if (!command_id.ok()) return ToGrpcStatus(command_id.status());
    response->set_command_id(command_id.value());
    return ::grpc::Status::OK;
  }

  ::grpc::Status ValidateRequest(const ::grpc::ServerContext& context,
                                 const std::string& robot_id) const {
    const ::grpc::Status status = Authorize(context);
    return status.ok() ? ValidateRobotId(robot_id) : status;
  }

  ::grpc::Status Authorize(const ::grpc::ServerContext& context) const {
    // allowlist 为空表示由启动配置保证的“无需额外 CN 筛选”模式；
    // 生产 mTLS 通常配置 CN 白名单，只有命中的证书身份才能控制机器人。
    if (allowed_client_common_names_.empty()) {
      return ::grpc::Status::OK;
    }
    const std::shared_ptr<const ::grpc::AuthContext> auth_context =
        context.auth_context();
    if (auth_context == nullptr) {
      return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED,
                            "mTLS client certificate is required");
    }
    for (const auto& identity : auth_context->GetPeerIdentity()) {
      const std::string common_name(identity.data(), identity.size());
      if (std::find(allowed_client_common_names_.begin(),
                    allowed_client_common_names_.end(),
                    common_name) != allowed_client_common_names_.end()) {
        return ::grpc::Status::OK;
      }
    }
    return ::grpc::Status(::grpc::StatusCode::PERMISSION_DENIED,
                          "client certificate identity is not authorized");
  }

  ::grpc::Status ValidateRobotId(const std::string& robot_id) const {
    if (robot_id != robot_id_) {
      return ::grpc::Status(::grpc::StatusCode::NOT_FOUND,
                            "robot_id is not served by this instance");
    }
    return ::grpc::Status::OK;
  }

  static void PopulateLease(const ControlLease& lease,
                            robot::v1::ControlLease* response) {
    response->set_lease_id(lease.id);
    response->set_client_id(lease.client_id);
    PopulateTimestamp(lease.expires_at_utc, response->mutable_expires_at());
    const auto remaining = lease.expires_at - std::chrono::steady_clock::now();
    response->set_expires_in_ms(std::max<std::int64_t>(
        0, std::chrono::duration_cast<std::chrono::milliseconds>(remaining)
               .count()));
  }

  const std::string robot_id_;
  RobotService* const service_;
  const std::vector<std::string> allowed_client_common_names_;
};

}  // namespace

Status RunGrpcServer(const GrpcServerOptions& options,
                     const std::string& robot_id, RobotService* service,
                     const volatile std::sig_atomic_t* stop_requested) {
  // 启动前校验配置，随后构造明文或双向 TLS 凭据并注册服务。
  if (options.listen_address.empty() || service == nullptr ||
      stop_requested == nullptr) {
    return Status(StatusCode::kInvalidArgument,
                  "gRPC listen address and executor are required");
  }
  if (options.allow_insecure_loopback &&
      !IsLoopbackListenAddress(options.listen_address)) {
    return Status(StatusCode::kInvalidArgument,
                  "insecure gRPC is permitted only on a loopback address");
  }
  if (!options.allow_insecure_loopback &&
      (options.trusted_client_ca_file.empty() ||
       options.server_certificate_chain_file.empty() ||
       options.server_private_key_file.empty() ||
       options.allowed_client_common_names.empty())) {
    return Status(StatusCode::kInvalidArgument,
                  "gRPC mTLS requires credentials and allowed identities");
  }

  std::shared_ptr<::grpc::ServerCredentials> credentials;
  if (options.allow_insecure_loopback) {
    credentials = ::grpc::InsecureServerCredentials();
  } else {
    const StatusOr<std::string> client_ca =
        ReadFile(options.trusted_client_ca_file);
    const StatusOr<std::string> certificate_chain =
        ReadFile(options.server_certificate_chain_file);
    const StatusOr<std::string> private_key =
        ReadFile(options.server_private_key_file);
    if (!client_ca.ok()) {
      return client_ca.status();
    }
    if (!certificate_chain.ok()) {
      return certificate_chain.status();
    }
    if (!private_key.ok()) {
      return private_key.status();
    }
    ::grpc::SslServerCredentialsOptions ssl_options;
    ssl_options.pem_root_certs = client_ca.value();
    ssl_options.pem_key_cert_pairs.push_back(
        {private_key.value(), certificate_chain.value()});
    ssl_options.client_certificate_request =
        GRPC_SSL_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY;
    credentials = ::grpc::SslServerCredentials(ssl_options);
  }

  RobotControlEndpoint endpoint(robot_id, service,
                                options.allowed_client_common_names);
  ::grpc::ServerBuilder builder;
  builder.AddListeningPort(options.listen_address, credentials);
  builder.RegisterService(&endpoint);
  std::unique_ptr<::grpc::Server> server = builder.BuildAndStart();
  if (server == nullptr) {
    return Status(StatusCode::kUnavailable, "failed to start the gRPC server");
  }
  // gRPC 自身负责接收线程；当前线程只监视进程信号，收到停止请求后
  // 给正在处理的 RPC 最多 5 秒完成收尾，再等待服务器彻底退出。
  while (*stop_requested == 0) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  server->Shutdown(std::chrono::system_clock::now() + std::chrono::seconds(5));
  server->Wait();
  return Status::Ok();
}

}  // namespace robot
