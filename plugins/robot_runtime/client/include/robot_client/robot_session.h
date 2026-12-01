#pragma once

#include <mutex>

#include "robot_client/robot_client.h"
#include "robot_client/robot_config.h"
#include "robot_client/robot_lease.h"
#include "robot_client/rpc/grpc_pool.h"

namespace robot_client {
// Owns one robot connection and control lease. Independent of any job runtime.
class RobotSession
{
public:
  explicit RobotSession(RobotSessionConfig config);
  ~RobotSession();
  Status                       Open();
  Status                       Check() const;
  Status                       Hold();
  Status                       Resume();
  Status                       Stop();
  Status                       Close();
  std::unique_ptr<RobotClient> CreateClient() const;
  const RobotSessionConfig&    config() const
  {
    return config_;
  }
  std::string lease_id() const
  {
    return lease_.id();
  }

private:
  const RobotSessionConfig             config_;
  const std::shared_ptr<grpc::Channel> channel_;
  RobotAdminClient                     admin_;
  std::mutex                           client_mutex_;
  std::unique_ptr<RobotClient>          session_client_;
  RobotLease                           lease_;
};
}  // namespace robot_client
