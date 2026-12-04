#pragma once

#include <atomic>
#include <optional>

#include <grpcpp/channel.h>

#include "robot/v1/robot.grpc.pb.h"
#include "robot_client/rpc/call_options.h"
#include "robot_client/rpc/status.h"

namespace robot_client {
struct LeaseExecution;
class RobotClient
{
public:
  RobotClient(std::shared_ptr<grpc::Channel> channel,
              std::string client_id, std::string lease_id,
              int move_timeout_ms, int io_timeout_ms, std::string robot_id);
  Status MoveJ(robot::v1::MoveJRequest request);
  Status MoveL(robot::v1::MoveLRequest request);
  Status MoveC(robot::v1::MoveCRequest request);
  Status AcquireControl();
  Status AcquireControl(Deadline deadline);
  Status ReleaseControl();
  Status ReleaseControl(Deadline deadline);
  Status PowerOn();
  Status PowerOn(Deadline deadline);
  void CloseExecution();
  void InvalidateExecution();
  Status Hold();
  Status Resume();
  // Lifecycle pauses are independent of explicit Hold/Resume/Stop commands.
  Status SetSessionPaused(bool pause);
  Status Stop(unsigned mode = 1);
  Status ClearFault();
  Status SetSpeed(unsigned ratio);
  Status RunProgram(const std::string& name);
  Status Jog(robot::v1::JogRequest request);
  Status WriteDO(unsigned index, bool value);
  StatusOr<bool> ReadDI(unsigned index);
  StatusOr<bool> ReadDO(unsigned index);
  StatusOr<robot::v1::RobotState> ReadState();
  StatusOr<robot::v1::AlarmList> ReadAlarms();

  // Options belong to this caller-owned client; do not mutate during a call.
  void SetCancellation(CancelCheck check) { options_.cancelled = std::move(check); }
  void SetDeadline(Deadline deadline) { options_.deadline = deadline; }

private:
  using Stub = robot::v1::RobotControlService::Stub;
  template <typename Request, typename Reply>
  using Method = grpc::Status (Stub::*)(grpc::ClientContext*, const Request&, Reply*);

  Deadline CallDeadline(int timeout_ms) const;
  template <typename Request, typename Reply>
  StatusOr<Reply> Call(Method<Request, Reply>, const Request&, Deadline,
                       bool* attempted = nullptr);
  enum class CommandKind { kWrite, kMotion, kStopOrRelease };
  template <typename Request>
  Status Execute(Method<Request, robot::v1::CommandAccepted> method, Request request,
                 Deadline deadline, CommandKind kind = CommandKind::kWrite,
                 std::optional<std::uint64_t> program_generation = {});
  template <typename Request>
  StatusOr<robot::v1::CommandAccepted> Submit(Method<Request, robot::v1::CommandAccepted> method,
                                              Request& request, Deadline deadline,
                                              bool* attempted = nullptr);
  StatusOr<robot::v1::Command> GetCommand(std::uint64_t id, Deadline deadline);
  Status WaitForCommand(std::uint64_t id, Deadline deadline, bool transition = false);
  Status StopInterruptedMotion();
  Status StopAndConfirmMotion(robot::v1::StopMode mode, Deadline deadline);
  void SetRecoveryRequired(bool required);
  Status SetPaused(bool pause, bool session = false);
  StatusOr<robot::v1::RobotState> ReadState(Deadline deadline);
  StatusOr<bool> ReadIo(unsigned index,
                        Method<robot::v1::ReadDigitalIoRequest, robot::v1::DigitalIoValue>);

  std::unique_ptr<Stub> stub_;
  std::shared_ptr<LeaseExecution> execution_;
  std::string client_id_, lease_id_, robot_id_;
  int move_timeout_ms_, io_timeout_ms_;
  CallOptions options_;
  std::atomic<bool> closing_{false};
};
}  // namespace robot_client
