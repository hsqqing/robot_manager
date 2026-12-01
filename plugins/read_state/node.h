#pragma once
#include "graph/runtime/node_runner.h"
#include "connection.h"
#include "parameters.h"
#include "status_mapping.h"
#include "execution_scope.h"

#include <optional>

namespace hf_nodes {
class ReadStateNode final : public graph::Node
{
public:
  graph::Status Configure(const ParameterMap& p) override
  {
    const auto closed = CloseConnection();
    if (!closed.IsOk()) return closed;
    for (const auto& kv : p)
      if (kv.first != "samples" && kv.first != "interval_ms" &&
          kv.first != "resource" && kv.first != "grpc")
        throw std::invalid_argument("unknown read_state parameter");
    grpc_     = RobotGrpcConfig::FromParameters(p);
    resource_ = p.count("resource") ? Get<std::string>(p, "resource") : "robot";
    if (resource_.empty())
      throw std::invalid_argument("empty robot resource");
    samples_ = Integer(p, "samples", 0, 1000000);
    interval_ms_ =
      p.count("interval_ms") ? Integer(p, "interval_ms", 1, 60000) : 100;
    return graph::Status::Ok();
  }
  graph::Status Prepare(graph::NodeContext&) override
  {
    const auto closed = CloseConnection();
    if (!closed.IsOk()) return closed;
    auto connection = RobotConnection::Create(resource_, grpc_);
    if (!connection.ok())
      return connection.status();
    connection_ = std::move(connection).value();
    return graph::Status::Ok();
  }
  graph::Status Pause(graph::PauseMode, graph::NodeContext&) override
  { return connection_ ? connection_->Pause() : graph::Status::Ok(); }
  graph::Status Resume(graph::NodeContext&) override
  { return connection_ ? connection_->Resume() : graph::Status::Ok(); }
  graph::Status Stop(graph::StopReason, graph::NodeContext&) override
  { return CloseConnection(); }
  graph::Status HandleData(graph::PortId,
                           const graph::BufferPtr&,
                           graph::NodeContext&,
                           graph::OutputEmitter&) override
  {
    return graph::Status::Error(graph::StatusCode::kFailedPrecondition,
                                "read_state is a source");
  }
  graph::Status Produce(graph::NodeContext&   ctx,
                        graph::OutputEmitter& out) override
  {
    if (!connection_)
      return graph::Status::Error(graph::StatusCode::kFailedPrecondition,
                                  "state node has not been prepared");
    auto client = connection_->CreateClient();
    client->SetCancellation(
      [token = ctx.cancellation()] { return token && token->IsCancelled(); });
    auto next_read = std::chrono::steady_clock::now();
    for (int count = 0; samples_ == 0 || count < samples_;) {
      for (;;) {
        auto ready = Checkpoint(ctx);
        if (!ready.IsOk())
          return ready;
        const auto now = std::chrono::steady_clock::now();
        if (now >= next_read)
          break;
        std::this_thread::sleep_until(
          std::min(next_read, now + std::chrono::milliseconds(5)));
      }
      client->SetDeadline(ExecutionDeadline(ctx));
      auto state = client->ReadState();
      if (!state.ok())
        return ToGraph(state.status());
      graph::Buffer b;
      b.type_id        = "robot.RobotSnapshot";
      b.schema_version = 1;
      b.stream_id      = "robot/state/pose";
      b.sequence       = state->sequence();
      b.timestamp_ns   = state->observed_at().seconds() * 1000000000LL +
                         state->observed_at().nanos();
      graph::ParameterArray joints;
      for (auto v : state->joints().degrees())
        joints.emplace_back(v);
      const auto& pose = state->tcp_pose();
      b.payload = ParameterValue(ParameterMap{
        {"joints", joints},
        {"pose", graph::ParameterArray{pose.x_mm(), pose.y_mm(),
                                       pose.z_mm(), pose.a_deg(),
                                       pose.b_deg(), pose.c_deg()}},
        {"x", pose.x_mm()},
        {"y", pose.y_mm()},
        {"z", pose.z_mm()},
        {"moving", state->moving()},
        {"connected", state->connected()},
        {"servo_on", state->servo_on()}});
      auto s    = out.Push(1, graph::MakeBuffer(std::move(b)));
      if (!s.IsOk())
        return s;
      if (samples_ != 0)
        ++count;
      next_read = std::chrono::steady_clock::now() +
                  std::chrono::milliseconds(interval_ms_);
    }
    return out.Complete(1);
  }

private:
  graph::Status CloseConnection()
  {
    if (!connection_) return graph::Status::Ok();
    const auto status = connection_->Close();
    connection_.reset();
    return status;
  }
  std::optional<RobotConnection> connection_;
  RobotGrpcConfig                grpc_;
  std::string                    resource_    = "robot";
  int                            samples_     = 1;
  int                            interval_ms_ = 100;
};
}  // namespace hf_nodes
