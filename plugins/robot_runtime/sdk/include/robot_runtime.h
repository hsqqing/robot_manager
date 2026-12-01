#pragma once

#include "graph/common/status_or.h"
#include "robot_client/robot_config.h"
#include "robot_client/rpc/status.h"

#include <memory>
#include <string>

namespace hf_nodes {

// Each prepared node owns a handle. Handles for the same resource and endpoint
// share a process-local device session and its control state. The last Release
// closes the session. Node RPC timeouts remain properties of the node's client.
class RobotSessionHandle final
{
public:
  ~RobotSessionHandle();
  RobotSessionHandle(const RobotSessionHandle&) = delete;
  RobotSessionHandle& operator=(const RobotSessionHandle&) = delete;

  robot_client::Status Pause();
  robot_client::Status Resume();
  robot_client::Status Stop();
  robot_client::Status Release();

  const robot_client::RobotSessionConfig& config() const;
  std::string lease_id() const;

private:
  struct Impl;
  explicit RobotSessionHandle(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;

  friend graph::StatusOr<std::shared_ptr<RobotSessionHandle>>
  AcquireRobotSession(const std::string&, robot_client::RobotSessionConfig);
};

// Runtime generates a unique lease owner. Acquisition and the last release of
// the same resource and endpoint are serialized, including lease cleanup.
// Different resources can connect and close independently. Existing users must
// agree on robot_id and lease settings for a shared resource and endpoint.
graph::StatusOr<std::shared_ptr<RobotSessionHandle>>
AcquireRobotSession(const std::string& resource,
                    robot_client::RobotSessionConfig config);

}  // namespace hf_nodes
