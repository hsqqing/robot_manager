#pragma once

#include "graph/common/status_or.h"
#include "parameters.h"
#include "robot_runtime.h"
#include "status_mapping.h"
#include "robot_client/robot_client.h"
#include "robot_client/rpc/grpc_pool.h"

namespace hf_nodes {
struct RobotGrpcConfig
{
  std::string endpoint;
  std::string robot_id;
  int         move_timeout_ms = 30000;
  int         io_timeout_ms   = 1000;
  int         lease_ttl_ms    = 3000;
  int         lease_renew_ms  = 1000;

  static RobotGrpcConfig FromParameters(const graph::ParameterMap& parameters)
  {
    const auto grpc = Get<graph::ParameterMap>(parameters, "grpc");
    for (const auto& entry : grpc)
      if (entry.first != "endpoint" && entry.first != "move_timeout_ms" &&
          entry.first != "io_timeout_ms" && entry.first != "robot_id" &&
          entry.first != "lease_ttl_ms" && entry.first != "lease_renew_ms")
        throw std::invalid_argument("unknown grpc option: " + entry.first);
    RobotGrpcConfig config;
    config.endpoint = Get<std::string>(grpc, "endpoint");
    if (config.endpoint.empty())
      throw std::invalid_argument("grpc.endpoint must not be empty");
    if (grpc.count("robot_id")) {
      config.robot_id = Get<std::string>(grpc, "robot_id");
      if (config.robot_id.empty())
        throw std::invalid_argument("grpc.robot_id must not be empty");
    }
    if (grpc.count("move_timeout_ms"))
      config.move_timeout_ms = Integer(grpc, "move_timeout_ms", 1, 3600000);
    if (grpc.count("io_timeout_ms"))
      config.io_timeout_ms = Integer(grpc, "io_timeout_ms", 1, 5000);
    if (grpc.count("lease_ttl_ms"))
      config.lease_ttl_ms = Integer(grpc, "lease_ttl_ms", 300, 60000);
    if (grpc.count("lease_renew_ms"))
      config.lease_renew_ms = Integer(grpc, "lease_renew_ms", 10, 20000);
    if (config.lease_renew_ms > config.lease_ttl_ms / 3)
      throw std::invalid_argument("lease_renew_ms must not exceed lease_ttl_ms / 3");
    return config;
  }
};

// Each node holds a runtime session handle until Stop or destruction.
struct RobotConnection
{
  std::string endpoint;
  std::string client_id;
  std::string lease_id;
  std::string robot_id;
  int         move_timeout_ms = 30000;
  int         io_timeout_ms   = 1000;
  std::shared_ptr<RobotSessionHandle> session;

  static graph::StatusOr<RobotConnection>
  Create(const std::string& resource, const RobotGrpcConfig&);
  std::unique_ptr<robot_client::RobotClient> CreateClient() const
  {
    return std::make_unique<robot_client::RobotClient>(
      robot_client::GrpcPool::Get(endpoint), client_id, lease_id,
      move_timeout_ms, io_timeout_ms, robot_id);
  }
  graph::Status Pause()
  { return session ? ToGraph(session->Pause()) : graph::Status::Ok(); }
  graph::Status Resume()
  { return session ? ToGraph(session->Resume()) : graph::Status::Ok(); }
  graph::Status Close()
  {
    if (!session) return graph::Status::Ok();
    const auto status = ToGraph(session->Release());
    session.reset();
    return status;
  }
};

inline graph::StatusOr<RobotConnection>
RobotConnection::Create(const std::string& resource,
                         const RobotGrpcConfig& config)
{
  robot_client::RobotSessionConfig session_config;
  session_config.endpoint = config.endpoint;
  session_config.robot_id = config.robot_id.empty() ? resource : config.robot_id;
  session_config.ttl_ms = config.lease_ttl_ms;
  session_config.renew_ms = config.lease_renew_ms;
  session_config.move_timeout_ms = config.move_timeout_ms;
  session_config.io_timeout_ms = config.io_timeout_ms;
  auto acquired = AcquireRobotSession(resource, std::move(session_config));
  if (!acquired.ok()) return acquired.status();

  RobotConnection result;
  result.session         = std::move(acquired).value();
  result.endpoint        = config.endpoint;
  result.move_timeout_ms = config.move_timeout_ms;
  result.io_timeout_ms   = config.io_timeout_ms;
  result.client_id       = result.session->config().client_id;
  result.robot_id        = result.session->config().robot_id;
  result.lease_id        = result.session->lease_id();
  return result;
}

}  // namespace hf_nodes
