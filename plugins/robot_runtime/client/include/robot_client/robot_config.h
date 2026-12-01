#pragma once
#include <string>

namespace robot_client {
struct RobotSessionConfig
{
  std::string endpoint, robot_id, client_id = "robot_host";
  int         ttl_ms = 3000, renew_ms = 1000;
  int         move_timeout_ms = 30000, io_timeout_ms = 1000;
};
}  // namespace robot_client
