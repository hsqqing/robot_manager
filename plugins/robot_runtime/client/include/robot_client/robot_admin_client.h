#pragma once
#include "robot/v1/robot.grpc.pb.h"
#include "robot_client/rpc/status.h"

#include <grpcpp/grpcpp.h>

namespace robot_client {
class RobotAdminClient
{
public:
  RobotAdminClient(std::shared_ptr<grpc::Channel> channel, std::string robot_id);

  StatusOr<robot::v1::ControlLease> AcquireLease(const std::string& client_id);
  StatusOr<robot::v1::ControlLease> RenewLease(const std::string& client_id,
                                                const std::string& lease_id);
  Status ReleaseLease(const std::string& client_id, const std::string& lease_id);

private:
  std::unique_ptr<robot::v1::RobotControlService::Stub> stub_;
  std::string robot_id_;
};
}  // namespace robot_client
