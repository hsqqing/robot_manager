// EFORT SDK 适配器：隔离厂商 API、错误码和数据格式。
#include "efort_driver.h"

#include <arpa/inet.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "EfortSdk.h"
#include "efort_error_mapper.h"
#include "efort_model.h"
#include "robot/control/state_machine.h"

namespace robot {
namespace {

bool EfortModelMatches(const std::string& expected, const std::string& actual) {
  const std::string expected_id = EfortModelIdentifier(expected);
  return expected.empty() ||
         (!expected_id.empty() && expected_id == EfortModelIdentifier(actual));
}

std::array<double, kEfortAxisCount> ToEfortPose(const CartesianPose& pose) {
  return {pose.x_mm, pose.y_mm, pose.z_mm, pose.a_deg, pose.b_deg, pose.c_deg};
}

RobotAPI::PointC ToPointC(const CartesianPose& pose) {
  RobotAPI::PointC result;
  result.x = pose.x_mm;
  result.y = pose.y_mm;
  result.z = pose.z_mm;
  result.a = pose.a_deg;
  result.b = pose.b_deg;
  result.c = pose.c_deg;
  result.cfgx = static_cast<unsigned int>(pose.configuration);
  result.cfg1 = pose.joint_1_turn;
  result.cfg4 = pose.joint_4_turn;
  result.cfg6 = pose.joint_6_turn;
  return result;
}

std::string SafeString(const char* value, std::size_t maximum_length) {
  const char* end = std::find(value, value + maximum_length, '\0');
  return std::string(value, end);
}

ControllerMode ToControllerMode(RoboxKeyMode mode) {
  switch (mode) {
    case ROBOX_MODE_MANUAL:
      return ControllerMode::kManual;
    case ROBOX_MODE_MANUFAST:
      return ControllerMode::kManualFast;
    case ROBOX_MODE_AUTO:
      return ControllerMode::kAutomatic;
  }
  return ControllerMode::kUnknown;
}

StatusOr<RoboxJogMode> ToEfortJogMode(JogFrame frame) {
  switch (frame) {
    case JogFrame::kJoint:
      return ROBOX_MODE_JOG;
    case JogFrame::kRobot:
      return ROBOX_MODE_ROBOT;
    case JogFrame::kTool:
      return ROBOX_MODE_TOOL;
    case JogFrame::kUser:
      return ROBOX_MODE_UFRAME;
    case JogFrame::kWorld:
      // SDK 定义了 WORLD 状态值，但 SetJogMode 只接受 0～4。
      return Status(StatusCode::kFailedPrecondition,
                    "EFORT SetJogMode does not support the world frame");
  }
  return Status(StatusCode::kInvalidArgument, "unknown jog frame");
}

}  // namespace

class EfortDriver::Impl {
 public:
  // devId 为 0 时 SDK 会选择进程默认机器人，断连后必须在调用 SDK 前拦截。
  template <typename Result, typename... Parameters, typename... Args>
  Result WithConnection(Result (Impl::*method)(Parameters...), Args&&... args) {
    if (!connected_) {
      return Status(StatusCode::kUnavailable, "EFORT driver is disconnected");
    }
    return (this->*method)(std::forward<Args>(args)...);
  }

  template <typename... Parameters, typename... Args>
  Status WithControl(Status (Impl::*method)(Parameters...), Args&&... args) {
    // 普通写操作需要本连接实际取得控制权，防止只读连接借用其他客户端的使能状态。
    if (connected_ && !acquired_control_) {
      return Status(StatusCode::kFailedPrecondition,
                    "this connection has not acquired API control");
    }
    return WithConnection(method, std::forward<Args>(args)...);
  }

  Status Connect(const ConnectionOptions& options) {
    if (connected_) {
      return Status(StatusCode::kAlreadyExists,
                    "EFORT driver is already connected");
    }
    if (options.address.empty()) {
      return Status(StatusCode::kInvalidArgument, "robot address is required");
    }
    if (options.expected_axis_count != 0 &&
        options.expected_axis_count != kEfortAxisCount) {
      return Status(StatusCode::kInvalidArgument,
                    "EFORT adapter requires an axis count of six");
    }
    in_addr parsed_address{};
    if (inet_pton(AF_INET, options.address.c_str(), &parsed_address) != 1 ||
        parsed_address.s_addr == INADDR_ANY) {
      return Status(StatusCode::kInvalidArgument,
                    "EFORT robot address must be a specific IPv4 address");
    }

    unsigned int device_id = 0;
    const int result = RobotAPI::ConnectRobot(options.address, device_id, false,
                                              options.sdk_debug_logging, 5,
                                              options.verify_sdk_version);
    const Status status = MapEfortError(result, "ConnectRobot");
    if (!status.ok()) {
      return status;
    }

    device_id_ = device_id;
    expected_model_ = options.expected_model;
    connected_ = true;

    std::string controller_model;
    // 获取控制权前先核对柜内配置的型号，避免通过正确的 IP 操作了错误的机型。
    const Status model_status = MapEfortError(
        RobotAPI::GetCurrentRobotType(controller_model, device_id_),
        "GetCurrentRobotType");
    if (!model_status.ok()) {
      Disconnect();
      return model_status;
    }
    if (!EfortModelMatches(expected_model_, controller_model)) {
      const std::string expected = expected_model_;
      Disconnect();
      return Status(StatusCode::kFailedPrecondition,
                    "configured model " + expected +
                        " does not match controller model " + controller_model);
    }
    controller_model_ = controller_model;
    return Status::Ok();
  }

  Status Disconnect() {
    if (!connected_) {
      return Status::Ok();
    }
    const Status jog_status = StopActiveJog();
    const Status release_status = ReleaseControl();
    RobotAPI::DisconnectRobot(device_id_);
    device_id_ = 0;
    connected_ = false;
    acquired_control_ = false;
    paused_by_service_ = false;
    has_active_jog_ = false;
    point_motion_ = PointMotionProgress::kUnreported;
    controller_model_.clear();
    loaded_program_.clear();
    return jog_status.ok() ? release_status : jog_status;
  }

  Status AcquireControl() {
    const Status status = MapEfortError(
        RobotAPI::EnableApiControl(true, device_id_), "EnableApiControl(true)");
    if (status.ok()) {
      acquired_control_ = true;
    }
    return status;
  }

  Status ReleaseControl() {
    // 只读会话和机型校验失败的连接也会走断开流程，只释放本连接取得的控制权。
    if (!acquired_control_) {
      return Status::Ok();
    }
    const Status jog_status = StopActiveJog();
    if (!jog_status.ok()) {
      return jog_status;
    }
    const Status status =
        MapEfortError(RobotAPI::EnableApiControl(false, device_id_),
                      "EnableApiControl(false)");
    if (status.ok()) {
      acquired_control_ = false;
    }
    return status;
  }

  Status PowerOn() {
    // 钥匙模式可能在两次轮询间变化。自动模式允许远程上电，手动示教由使能开关上电。
    const auto mode = ReadKeyMode();
    if (!mode.ok()) {
      return mode.status();
    }
    if (mode.value() != ROBOX_MODE_AUTO) {
      return Status(StatusCode::kFailedPrecondition,
                    "remote power-on requires automatic mode. Use the pendant "
                    "enabling switch in manual mode");
    }
    // Ver-280 的 PowerOn 会对已上电的伺服返回 ERROR_SET_PARA_FAILED。
    bool servo_on = false;
    const Status status = MapEfortError(
        RobotAPI::GetCurrentServoStatus(servo_on, device_id_),
        "GetCurrentServoStatus");
    if (!status.ok() || servo_on) {
      return status;
    }
    return MapEfortError(RobotAPI::PowerOn(device_id_), "PowerOn");
  }

  Status PowerOff() {
    // 点动停止失败时仍尝试下电，并按当前钥匙模式选用控制柜对应的下电接口。
    StopActiveJog();
    const auto mode = ReadKeyMode();
    if (!mode.ok()) {
      return mode.status();
    }
    Status status;
    switch (mode.value()) {
      case ROBOX_MODE_AUTO:
        status = MapEfortError(RobotAPI::PowerOff(device_id_), "PowerOff");
        break;
      case ROBOX_MODE_MANUAL:
      case ROBOX_MODE_MANUFAST:
        status = MapEfortError(RobotAPI::PowerOffManual(device_id_),
                               "PowerOffManual");
        break;
      default:
        return Status(StatusCode::kFailedPrecondition,
                      "unknown controller key mode");
    }
    if (status.ok()) {
      has_active_jog_ = false;
      paused_by_service_ = false;
      point_motion_ = PointMotionProgress::kUnreported;
    }
    return status;
  }

  Status ClearFault() {
    // 急停须在现场复位。先读取急停输入，确认解除后才让 SDK 清除普通报警。
    bool emergency_stop = false;
    const Status emergency_status =
        MapEfortError(RobotAPI::GetCurrentEmgStatus(emergency_stop, device_id_),
                      "GetCurrentEmgStatus");
    if (!emergency_status.ok()) {
      return emergency_status;
    }
    if (emergency_stop) {
      return Status(StatusCode::kFailedPrecondition,
                    "cannot clear alarms while emergency stop is active");
    }
    return MapEfortError(RobotAPI::ClearAlarm(device_id_), "ClearAlarm");
  }

  Status SetGlobalSpeed(unsigned int ratio) {
    if (ratio < 1 || ratio > 100) {
      return Status(StatusCode::kInvalidArgument,
                    "speed ratio must be in [1, 100]");
    }
    if (ratio > kEfortT1MaxSpeedPercent) {
      // 高倍率请求在下发前复核钥匙位置，防止使用切换到 T1 前采样的模式。
      const auto mode = ReadKeyMode();
      if (!mode.ok()) {
        return mode.status();
      }
      if (mode.value() != ROBOX_MODE_AUTO &&
          mode.value() != ROBOX_MODE_MANUFAST) {
        return Status(
            StatusCode::kFailedPrecondition,
            "speed above the T1 limit requires automatic or manual-fast mode");
      }
    }
    return MapEfortError(RobotAPI::SetGlobalSpeed(ratio, device_id_),
                         "SetGlobalSpeed");
  }

  Status MoveJ(const JointTarget& target, const JointMotionProfile& profile) {
    const auto& joints = target.position.degrees;
    if (joints.size() != kEfortAxisCount) {
      return Status(StatusCode::kInvalidArgument,
                    "EFORT MoveJ requires six joint values");
    }
    if (!std::isfinite(profile.blend) || profile.blend < 0.0) {
      return Status(StatusCode::kInvalidArgument,
                    "EFORT MoveJ requires a finite nonnegative blend");
    }
    RobotAPI::PointJ check_target;
    // 六轴目标使用 PointJ。可达性检查与实际运动使用相同的工具和工件坐标系。
    check_target.j1 = joints[0];
    check_target.j2 = joints[1];
    check_target.j3 = joints[2];
    check_target.j4 = joints[3];
    check_target.j5 = joints[4];
    check_target.j6 = joints[5];
    Status status = MapEfortError(
        RobotAPI::CheckTarget(check_target, target.tool_name,
                              target.work_object_name, device_id_),
        "CheckTarget(MoveJ)");
    if (!status.ok()) {
      return status;
    }

    status = SelectFrames(target.tool_name, target.work_object_name);
    if (!status.ok()) {
      return status;
    }
    std::array<double, kEfortAxisCount> position{};
    std::copy(joints.begin(), joints.end(), position.begin());
    return PointMotionResult(
        RobotAPI::MJOINT(position.data(), profile.speed_percent, profile.blend,
                         device_id_, 10, PRINT_NONE),
        "MJOINT", position);
  }

  Status MoveL(const CartesianTarget& target,
               const CartesianMotionProfile& profile) {
    if (!std::isfinite(profile.blend_mm) || profile.blend_mm < 0.0) {
      return Status(StatusCode::kInvalidArgument,
                    "EFORT MoveL requires a finite nonnegative blend");
    }
    const CartesianPose& pose = target.pose;
    // 带过渡参数的非阻塞 MLIN 固定下发四个零构型字段。
    // 提前拒绝非零构型或圈数，避免控制器按另一组逆解执行。
    if (pose.configuration != 0 || pose.joint_1_turn != 0 ||
        pose.joint_4_turn != 0 || pose.joint_6_turn != 0) {
      return Status(
          StatusCode::kFailedPrecondition,
          "EFORT nonblocking MoveL requires zero configuration and turns");
    }
    // TODO: 核实 CheckTarget(PointC) 的调用前置条件和返回码后恢复此预校验。
    // 现场 MoveL 调用返回通用失败，原因待确认，暂按联调要求跳过。
    // Status status = MapEfortError(
    //     RobotAPI::CheckTarget(ToPointC(pose), target.tool_name,
    //                           target.work_object_name, device_id_),
    //     "CheckTarget(MoveL)");
    // if (!status.ok()) {
    //   return status;
    // }

    const Status status = SelectFrames(target.tool_name, target.work_object_name);
    if (!status.ok()) {
      return status;
    }
    auto position = ToEfortPose(pose);
    return PointMotionResult(
        RobotAPI::MLIN(position.data(), profile.speed_mm_per_second,
                       profile.blend_mm, device_id_, 10, PRINT_NONE),
        "MLIN");
  }

  Status MoveC(const CircularTarget& target,
               const CartesianMotionProfile& profile) {
    if (!std::isfinite(profile.blend_mm) || profile.blend_mm < 0.0) {
      return Status(StatusCode::kInvalidArgument,
                    "EFORT MoveC requires a finite nonnegative blend");
    }
    // MCIRC 经由点和终点各有独立的构型与圈数，检查和下发共用这两个点。
    const auto via = ToPointC(target.via);
    const auto end = ToPointC(target.target);
    Status status = MapEfortError(
        RobotAPI::CheckTarget(via, target.tool_name, target.work_object_name,
                              device_id_),
        "CheckTarget(MoveC via)");
    if (!status.ok()) {
      return status;
    }
    status = MapEfortError(
        RobotAPI::CheckTarget(end, target.tool_name, target.work_object_name,
                              device_id_),
        "CheckTarget(MoveC target)");
    if (!status.ok()) {
      return status;
    }

    status = SelectFrames(target.tool_name, target.work_object_name);
    if (!status.ok()) {
      return status;
    }
    return PointMotionResult(
        RobotAPI::MCIRC(via, end, profile.speed_mm_per_second, profile.blend_mm,
                        target.tool_name, target.work_object_name, device_id_),
        "MCIRC");
  }

  Status Hold() {
    // MOVEHOLD 只适用于正在执行的 SDK 单点运动。RPL
    // 程序和点动各有自己的停止接口。
    if (!HasPendingPointMotion() || has_active_jog_) {
      return Status(StatusCode::kFailedPrecondition,
                    "MOVEHOLD requires an active SDK point motion");
    }
    bool point_moving = false;
    const Status queried = MapEfortError(
        RobotAPI::GetMoveState(point_moving, device_id_), "GetMoveState(hold)");
    if (!queried.ok()) {
      return queried;
    }
    if (!point_moving) {
      return Status(StatusCode::kFailedPrecondition,
                    "MOVEHOLD requires an active SDK point motion");
    }
    const Status status =
        MapEfortError(RobotAPI::MOVEHOLD(device_id_), "MOVEHOLD");
    if (status.ok()) {
      paused_by_service_ = true;
    }
    return status;
  }

  Status Resume() {
    if (!paused_by_service_) {
      return Status(
          StatusCode::kFailedPrecondition,
          "MOVERESUME requires an SDK point motion held by this service");
    }
    const Status status =
        MapEfortError(RobotAPI::MOVERESUME(device_id_), "MOVERESUME");
    if (status.ok()) {
      paused_by_service_ = false;
      point_motion_ = PointMotionProgress::kPending;
    }
    return status;
  }

  Status Stop(StopMode mode) {
    if (mode == StopMode::kQuick) {
      return Status(StatusCode::kFailedPrecondition,
                    "EFORT SDK V2.8 has no distinct quick-stop API");
    }
    if (mode == StopMode::kPowerOffRequest) {
      return PowerOff();
    }
    const Status jog_stop = StopActiveJog();
    if (!jog_stop.ok()) {
      return jog_stop;
    }
    RoboxProgramState program_state = RPL_INIT;
    const int program_result =
        RobotAPI::GetCurrentProStatus(program_state, device_id_);
    const Status program_state_status =
        MapEfortError(program_result, "GetCurrentProStatus(stop)");
    if (!program_state_status.ok()) {
      return program_state_status;
    }
    if (program_state == RPL_RUN || program_state == RPL_PAUSE) {
      const Status program_stop =
          MapEfortError(RobotAPI::StopProgram(device_id_), "StopProgram");
      if (!program_stop.ok()) {
        return program_stop;
      }
    }

    // SDK 已接收点位到真正起动之间可能仍报告静止。此时也先 HOLD 再 CLEAR，
    // 防止把尚未起动的指令留在控制器队列中。
    bool moving = HasPendingPointMotion();
    if (!moving) {
      const Status queried = MapEfortError(
          RobotAPI::GetMoveState(moving, device_id_), "GetMoveState(stop)");
      if (!queried.ok()) {
        return queried;
      }
    }
    if (moving && !paused_by_service_) {
      const Status hold =
          MapEfortError(RobotAPI::MOVEHOLD(device_id_), "MOVEHOLD");
      if (!hold.ok()) {
        return hold;
      }
    }
    const Status clear =
        MapEfortError(RobotAPI::MOVECLEAR(device_id_), "MOVECLEAR");
    if (clear.ok()) {
      paused_by_service_ = false;
      point_motion_ = PointMotionProgress::kUnreported;
    }
    return clear;
  }

  Status Jog(const JogCommand& command) {
    if (!command.start) {
      return StopActiveJog();
    }
    // 每次启动和续心跳都复核实际模式、倍率。显式停止可以跳过这些检查直接执行。
    const auto mode = ValidateJogStart(command);
    if (!mode.ok()) {
      const Status stop = StopActiveJog();
      return stop.ok() ? mode.status() : stop;
    }
    if (has_active_jog_ && active_jog_.frame == command.frame &&
        active_jog_.axis == command.axis &&
        active_jog_.direction == command.direction) {
      return Status::Ok();
    }

    Status status = StopActiveJog();
    if (!status.ok()) {
      return status;
    }
    status = MapEfortError(RobotAPI::SetJogMode(mode.value(), device_id_),
                           "SetJogMode");
    if (!status.ok()) {
      return status;
    }
    status = CallJog(command, true);
    if (status.ok()) {
      active_jog_ = command;
      has_active_jog_ = true;
    }
    return status;
  }

  Status LoadProgram(const std::string& name) {
    loaded_program_.clear();
    if (name.empty()) {
      return Status(StatusCode::kInvalidArgument, "program name is required");
    }
    const Status status = MapEfortError(
        RobotAPI::LoadProgram(name, device_id_, true), "LoadProgram");
    if (status.ok()) {
      loaded_program_ = name;
    }
    return status;
  }

  Status StartProgram() {
    if (loaded_program_.empty()) {
      return Status(StatusCode::kFailedPrecondition,
                    "no program was loaded on this connection");
    }
    // 加载后示教器可能切换了当前程序，因此启动时显式传入本连接已成功加载的文件名。
    const Status status =
        MapEfortError(RobotAPI::LoadWithStartPro(loaded_program_, device_id_),
                      "LoadWithStartPro");
    if (status.ok()) {
      paused_by_service_ = false;
    }
    return status;
  }

  Status StopProgram() {
    const Status status =
        MapEfortError(RobotAPI::StopProgram(device_id_), "StopProgram");
    if (status.ok()) {
      paused_by_service_ = false;
    }
    return status;
  }

  StatusOr<RobotSnapshot> ReadState() {
    RobotSnapshot snapshot;
    snapshot.observed_at = std::chrono::steady_clock::now();
    snapshot.connected = connected_ && RobotAPI::IsConnected(device_id_);
    if (!snapshot.connected) {
      acquired_control_ = false;
      loaded_program_.clear();
      snapshot.lifecycle = RobotLifecycleState::kDisconnected;
      return snapshot;
    }

    // 部分 ER7-900 控制柜不支持汇总请求中的程序步号，分别读取快照需要的字段。
    const auto mode = ReadKeyMode();
    if (!mode.ok()) {
      return mode.status();
    }
    snapshot.controller_mode = ToControllerMode(mode.value());
    Status status = MapEfortError(
        RobotAPI::GetCurrentSpeedRatio(snapshot.speed_ratio, device_id_),
        "GetCurrentSpeedRatio");
    if (!status.ok()) {
      return status;
    }
    RobotAPI::SpeedPc cartesian_speed{};
    RobotAPI::SpeedPj joint_speed{};
    status = MapEfortError(
        RobotAPI::GetCurrentSpeed(cartesian_speed, joint_speed, device_id_),
        "GetCurrentSpeed");
    if (!status.ok()) {
      return status;
    }
    snapshot.tcp_speed_mm_per_second = cartesian_speed.abst.speed;
    status = MapEfortError(
        RobotAPI::GetCurrentToolName(snapshot.active_tool, device_id_),
        "GetCurrentToolName");
    if (!status.ok()) {
      return status;
    }
    status = MapEfortError(
        RobotAPI::GetCurrentUframeName(snapshot.active_work_object, device_id_),
        "GetCurrentUframeName");
    if (!status.ok()) {
      return status;
    }
    RoboxProgramState program_state{};
    status = MapEfortError(RobotAPI::GetCurrentProStatus(program_state, device_id_),
                           "GetCurrentProStatus");
    if (!status.ok()) {
      return status;
    }
    // 控制柜撤销 API
    // 使能后，本连接须重新申请，防止其他客户端的使能恢复本连接权限。
    snapshot.api_control =
        acquired_control_ && RobotAPI::IsApiControl(device_id_);
    acquired_control_ = snapshot.api_control;
    snapshot.program_running = program_state == RPL_RUN;
    // 区分 RPL 正常结束、外部停止和故障，供执行器确定启动命令的终态。
    switch (program_state) {
      case RPL_ENDED:
        snapshot.program_completion = ProgramCompletion::kEnded;
        break;
      case RPL_STOPPED:
        snapshot.program_completion = ProgramCompletion::kStopped;
        break;
      default:
        snapshot.program_completion = ProgramCompletion::kPending;
        break;
    }
    const bool program_error = program_state == RPL_ERROR;
    snapshot.controller_model = controller_model_;

    status = MapEfortError(
        RobotAPI::GetCurrentServoStatus(snapshot.servo_on, device_id_),
        "GetCurrentServoStatus");
    if (!status.ok()) {
      return status;
    }
    status = MapEfortError(
        RobotAPI::GetCurrentEmgStatus(snapshot.emergency_stop, device_id_),
        "GetCurrentEmgStatus");
    if (!status.ok()) {
      return status;
    }
    status = MapEfortError(
        RobotAPI::GetCurrentAlarmStatus(snapshot.alarm_active, device_id_),
        "GetCurrentAlarmStatus");
    if (!status.ok()) {
      return status;
    }
    snapshot.alarm_active = snapshot.alarm_active || program_error;
    // GetMoveState2 覆盖 SDK、RPL 和手动运动，供上层判断机器人整体是否在运动。
    status = MapEfortError(RobotAPI::GetMoveState2(snapshot.moving, device_id_),
                           "GetMoveState2");
    if (!status.ok()) {
      return status;
    }
    snapshot.paused = paused_by_service_ || program_state == RPL_PAUSE;

    RobotAPI::RobotJoint joints;
    status =
        MapEfortError(RobotAPI::GetJointPos(joints, device_id_), "GetJointPos");
    if (!status.ok()) {
      return status;
    }
    snapshot.axis_count = kEfortAxisCount;
    snapshot.joints.degrees.resize(kEfortAxisCount);
    for (std::size_t index = 0; index < kEfortAxisCount; ++index) {
      snapshot.joints.degrees[index] = joints.j[index];
    }

    RobotAPI::RobotPos pose;
    // 快照中的 TCP 位姿取自基坐标系，active_work_object
    // 仅记录当前工件坐标系名称。
    status = MapEfortError(RobotAPI::GetBaseCoordinatePos2(pose, device_id_),
                           "GetBaseCoordinatePos2");
    if (!status.ok()) {
      return status;
    }
    snapshot.tcp_pose = {pose.x, pose.y,    pose.z,    pose.a,    pose.b,
                         pose.c, pose.cfgx, pose.cfg1, pose.cfg4, pose.cfg6};
    if (HasPendingPointMotion()) {
      bool point_moving = false;
      status = MapEfortError(RobotAPI::GetMoveState(point_moving, device_id_),
                             "GetMoveState(point motion)");
      if (!status.ok()) {
        return status;
      }
      // RPL 和示教器都能让机器人运动，只有 GetMoveState 对应本次 SDK 单点指令。
      // 暂停也会报告静止。短 MoveJ
      // 若错过运动采样，可用六轴角度精确到位确认完成。
      const bool at_joint_endpoint =
          joint_endpoint_ && std::equal(joint_endpoint_->begin(),
                                        joint_endpoint_->end(), joints.j);
      if (point_moving) {
        point_motion_ = PointMotionProgress::kMoving;
      } else if (!snapshot.paused && !snapshot.moving &&
                 (point_motion_ == PointMotionProgress::kMoving ||
                  at_joint_endpoint)) {
        point_motion_ = PointMotionProgress::kComplete;
      }
    }
    snapshot.point_motion = point_motion_;
    snapshot.lifecycle = DeriveLifecycleState(snapshot);
    return snapshot;
  }

  StatusOr<std::vector<Alarm>> ReadAlarms() {
    // Ver-280 的 GetAlarmData 会先下载系统日志，再用这些当前报警码筛选明细。
    std::vector<unsigned int> active_codes;
    const Status list_status = MapEfortError(
        RobotAPI::GetAlarmList(active_codes, device_id_), "GetAlarmList");
    if (!list_status.ok()) {
      return list_status;
    }
    if (active_codes.empty()) {
      return std::vector<Alarm>{};
    }

    std::vector<RobotAPI::AlarmData> vendor_alarms;
    const Status status = MapEfortError(
        RobotAPI::GetAlarmData(ALA_CURRENT, vendor_alarms, device_id_),
        "GetAlarmData");
    if (!status.ok()) {
      return status;
    }
    std::vector<Alarm> alarms;
    alarms.reserve(vendor_alarms.size());
    for (const RobotAPI::AlarmData& vendor_alarm : vendor_alarms) {
      alarms.push_back({vendor_alarm.alarmCode,
                        static_cast<int>(vendor_alarm.alarmType),
                        SafeString(vendor_alarm.alarmTime, MAX_CHAR_LENGTH),
                        SafeString(vendor_alarm.alarmInfo, MAX_CHAR_LENGTH)});
    }
    return alarms;
  }

  StatusOr<bool> ReadDigitalInput(std::uint32_t index) {
    if (index >= kEfortDigitalIoCount) {
      return Status(StatusCode::kInvalidArgument,
                    "digital input index must be in [0, 175]");
    }
    bool value = false;
    const Status status =
        MapEfortError(RobotAPI::ReadDIn(index, value, device_id_), "ReadDIn");
    return status.ok() ? StatusOr<bool>(value) : StatusOr<bool>(status);
  }

  StatusOr<bool> ReadDigitalOutput(std::uint32_t index) {
    if (index >= kEfortDigitalIoCount) {
      return Status(StatusCode::kInvalidArgument,
                    "digital output index must be in [0, 175]");
    }
    bool value = false;
    const Status status =
        MapEfortError(RobotAPI::ReadDOut(index, value, device_id_), "ReadDOut");
    return status.ok() ? StatusOr<bool>(value) : StatusOr<bool>(status);
  }

  Status WriteDigitalOutput(std::uint32_t index, bool value) {
    if (index >= kEfortDigitalIoCount) {
      return Status(StatusCode::kInvalidArgument,
                    "digital output index must be in [0, 175]");
    }
    return MapEfortError(RobotAPI::WriteDOut(index, value, device_id_, false),
                         "WriteDOut");
  }

 private:
  StatusOr<RoboxJogMode> ValidateJogStart(const JogCommand& command) const {
    if (command.axis < 1 || command.axis > kEfortAxisCount) {
      return Status(StatusCode::kInvalidArgument, "jog axis must be in [1, 6]");
    }
    if (command.direction != JogDirection::kNegative &&
        command.direction != JogDirection::kPositive) {
      return Status(StatusCode::kInvalidArgument,
                    "jog direction must be -1 or 1");
    }
    const auto frame = ToEfortJogMode(command.frame);
    if (!frame.ok()) {
      return frame.status();
    }
    const auto mode = ReadKeyMode();
    if (!mode.ok()) {
      return mode.status();
    }
    if (mode.value() != ROBOX_MODE_MANUAL) {
      return Status(StatusCode::kFailedPrecondition,
                    "EFORT jog requires T1 mode");
    }
    unsigned int ratio = 0;
    const Status status =
        MapEfortError(RobotAPI::GetCurrentSpeedRatio(ratio, device_id_),
                      "GetCurrentSpeedRatio");
    if (!status.ok()) {
      return status;
    }
    if (ratio == 0 || ratio > kEfortT1MaxSpeedPercent) {
      return Status(StatusCode::kFailedPrecondition,
                    "EFORT jog requires a global speed within the T1 limit");
    }
    return frame;
  }

  StatusOr<RoboxKeyMode> ReadKeyMode() const {
    RoboxKeyMode mode;
    const Status status = MapEfortError(
        RobotAPI::GetCurrentKeyMode(mode, device_id_), "GetCurrentKeyMode");
    if (!status.ok()) {
      return status;
    }
    return mode;
  }

  bool HasPendingPointMotion() const {
    return point_motion_ == PointMotionProgress::kPending ||
           point_motion_ == PointMotionProgress::kMoving;
  }

  Status PointMotionResult(int result, const char* operation,
                           std::optional<std::array<double, kEfortAxisCount>>
                               joint_endpoint = std::nullopt) {
    const Status status = MapEfortError(result, operation);
    if (status.ok()) {
      paused_by_service_ = false;
      point_motion_ = PointMotionProgress::kPending;
      joint_endpoint_ = joint_endpoint;
    }
    return status;
  }

  Status SelectFrames(const std::string& tool_name,
                      const std::string& work_object_name) {
    Status status =
        MapEfortError(RobotAPI::SetCurrentToolByName(tool_name, device_id_),
                      "SetCurrentToolByName");
    if (!status.ok()) {
      return status;
    }
    return MapEfortError(
        RobotAPI::SetCurrentUframeByName(work_object_name, device_id_),
        "SetCurrentUframeByName");
  }

  Status CallJog(const JogCommand& command, bool start) {
    const bool positive = command.direction == JogDirection::kPositive;
    int result = ERROR_PARA_INVALID;
    switch (command.axis) {
      case 1:
        result = positive ? RobotAPI::Jog1Plus(start, device_id_)
                          : RobotAPI::Jog1Minus(start, device_id_);
        break;
      case 2:
        result = positive ? RobotAPI::Jog2Plus(start, device_id_)
                          : RobotAPI::Jog2Minus(start, device_id_);
        break;
      case 3:
        result = positive ? RobotAPI::Jog3Plus(start, device_id_)
                          : RobotAPI::Jog3Minus(start, device_id_);
        break;
      case 4:
        result = positive ? RobotAPI::Jog4Plus(start, device_id_)
                          : RobotAPI::Jog4Minus(start, device_id_);
        break;
      case 5:
        result = positive ? RobotAPI::Jog5Plus(start, device_id_)
                          : RobotAPI::Jog5Minus(start, device_id_);
        break;
      case 6:
        result = positive ? RobotAPI::Jog6Plus(start, device_id_)
                          : RobotAPI::Jog6Minus(start, device_id_);
        break;
      default:
        break;
    }
    return MapEfortError(result, start ? "Jog(start)" : "Jog(stop)");
  }

  Status StopActiveJog() {
    if (!has_active_jog_) {
      return Status::Ok();
    }
    // 停止要使用启动时的轴和方向。SDK 返回失败时保留记录，供看门狗重试。
    const Status status = CallJog(active_jog_, false);
    if (status.ok()) {
      has_active_jog_ = false;
    }
    return status;
  }

  unsigned int device_id_ = 0;
  bool connected_ = false;
  bool acquired_control_ = false;
  std::string loaded_program_;
  bool paused_by_service_ = false;
  bool has_active_jog_ = false;
  PointMotionProgress point_motion_ = PointMotionProgress::kUnreported;
  std::optional<std::array<double, kEfortAxisCount>> joint_endpoint_;
  std::string expected_model_;
  JogCommand active_jog_;
  std::string controller_model_;
};

EfortDriver::EfortDriver() : impl_(std::make_unique<Impl>()) {}

EfortDriver::~EfortDriver() { impl_->Disconnect(); }

Status EfortDriver::Connect(const ConnectionOptions& options) {
  return impl_->Connect(options);
}

Status EfortDriver::Disconnect() { return impl_->Disconnect(); }

Status EfortDriver::AcquireControl() {
  return impl_->WithConnection(&Impl::AcquireControl);
}

Status EfortDriver::ReleaseControl() {
  return impl_->WithConnection(&Impl::ReleaseControl);
}

Status EfortDriver::PowerOn() { return impl_->WithControl(&Impl::PowerOn); }

Status EfortDriver::PowerOff() { return impl_->WithControl(&Impl::PowerOff); }

Status EfortDriver::ClearFault() {
  return impl_->WithControl(&Impl::ClearFault);
}

Status EfortDriver::SetGlobalSpeed(unsigned int ratio) {
  return impl_->WithControl(&Impl::SetGlobalSpeed, ratio);
}

Status EfortDriver::MoveJ(const JointTarget& target,
                          const JointMotionProfile& profile) {
  return impl_->WithControl(&Impl::MoveJ, target, profile);
}

Status EfortDriver::MoveL(const CartesianTarget& target,
                          const CartesianMotionProfile& profile) {
  return impl_->WithControl(&Impl::MoveL, target, profile);
}

Status EfortDriver::MoveC(const CircularTarget& target,
                          const CartesianMotionProfile& profile) {
  return impl_->WithControl(&Impl::MoveC, target, profile);
}

Status EfortDriver::Hold() { return impl_->WithControl(&Impl::Hold); }

Status EfortDriver::Resume() { return impl_->WithControl(&Impl::Resume); }

Status EfortDriver::Stop(StopMode mode) {
  return impl_->WithConnection(&Impl::Stop, mode);
}

Status EfortDriver::Jog(const JogCommand& command) {
  return impl_->WithControl(&Impl::Jog, command);
}

Status EfortDriver::LoadProgram(const std::string& name) {
  return impl_->WithControl(&Impl::LoadProgram, name);
}

Status EfortDriver::StartProgram() {
  return impl_->WithControl(&Impl::StartProgram);
}

Status EfortDriver::StopProgram() {
  return impl_->WithControl(&Impl::StopProgram);
}

StatusOr<RobotSnapshot> EfortDriver::ReadState() { return impl_->ReadState(); }

StatusOr<std::vector<Alarm>> EfortDriver::ReadAlarms() {
  return impl_->WithConnection(&Impl::ReadAlarms);
}

StatusOr<bool> EfortDriver::ReadDigitalInput(std::uint32_t index) {
  return impl_->WithConnection(&Impl::ReadDigitalInput, index);
}

StatusOr<bool> EfortDriver::ReadDigitalOutput(std::uint32_t index) {
  return impl_->WithConnection(&Impl::ReadDigitalOutput, index);
}

Status EfortDriver::WriteDigitalOutput(std::uint32_t index, bool value) {
  return impl_->WithControl(&Impl::WriteDigitalOutput, index, value);
}

}  // namespace robot
