#pragma once
#include "graph/runtime/node_runner.h"
#include "connection.h"
#include "parameters.h"
#include "status_mapping.h"
#include "execution_scope.h"

#include <type_traits>
#include <utility>
#include <optional>
#include <set>
#include <stdexcept>
namespace hf_nodes {
enum class Command {
  MoveJ,
  MoveL,
  MoveC,
  Hold,
  Resume,
  Stop,
  SetSpeed,
  ClearFault,
  RunProgram,
  IoRead,
  IoWrite,
  WaitDI,
  ReadAlarms
};
template <Command command>
class RobotCommandNode final : public graph::Node
{
public:
  graph::Status Configure(const ParameterMap& p) override
  {
    const auto closed = CloseConnection();
    if (!closed.IsOk()) return closed;
    grpc_ = RobotGrpcConfig::FromParameters(p);
    joints_.Clear();
    input_target_.clear();
    tool_        = "tool0";
    work_object_ = "wobj0";
    resource_ = p.count("resource") ? Get<std::string>(p, "resource") : "robot";
    if (resource_.empty())
      throw std::invalid_argument("empty robot resource");
    std::set<std::string> allowed{"resource", "grpc"};
    if constexpr (command == Command::MoveJ || command == Command::MoveL ||
                  command == Command::MoveC) {
      allowed.insert("profile");
      allowed.insert("target_from_input");
      allowed.insert("tool");
      allowed.insert("work_object");
      if (p.count("target_from_input"))
        input_target_ = Get<std::string>(p, "target_from_input");
      if (p.count("tool"))
        tool_ = Get<std::string>(p, "tool");
      if (p.count("work_object"))
        work_object_ = Get<std::string>(p, "work_object");
      if (p.count("target") == p.count("target_from_input") ||
          (p.count("target_from_input") && input_target_.empty()))
        throw std::invalid_argument(
          "exactly one target or target_from_input is required");
      auto              profile = Get<ParameterMap>(p, "profile");
      const bool        joint   = command == Command::MoveJ;
      const std::string speed = joint ? "speed_percent" : "speed_mm_per_second";
      const std::string blend = joint ? "blend" : "blend_mm";
      for (const auto& kv : profile)
        if (kv.first != speed && kv.first != blend)
          throw std::invalid_argument("unknown motion profile field");
      speed_ = Integer(profile, speed, 1, joint ? 100 : 10000);
      blend_ = profile.count(blend) ? Number(profile.at(blend)) : 0;
      if (blend_ != 0)
        throw std::invalid_argument(
          "discrete motion requires zero blend; use a trajectory operation for "
          "continuous motion");
      if constexpr (command == Command::MoveJ) {
        allowed.insert("target");
        if (input_target_.empty())
          for (const auto& v : Get<graph::ParameterArray>(p, "target"))
            joints_.add_degrees(Number(v));
        if (input_target_.empty() && !joints_.degrees_size())
          throw std::invalid_argument("empty joint target");
      }
      else if constexpr (command == Command::MoveL) {
        allowed.insert("target");
        if (input_target_.empty())
          target_ = Cartesian(p, "target");
      }
      else {
        allowed.insert("via");
        allowed.insert("target");
        via_ = Cartesian(p, "via");
        if (input_target_.empty())
          target_ = Cartesian(p, "target");
      }
    }
    if constexpr (command == Command::SetSpeed) {
      allowed.insert("ratio");
      ratio_ = Integer(p, "ratio", 1, 100);
    }
    if constexpr (command == Command::Stop) {
      allowed.insert("mode");
      ratio_ = p.count("mode") ? Integer(p, "mode", 0, 2) : 1;
    }
    if constexpr (command == Command::RunProgram) {
      allowed.insert("name");
      name_ = Get<std::string>(p, "name");
      if (name_.empty())
        throw std::invalid_argument("empty program");
    }
    if constexpr (command == Command::IoRead || command == Command::IoWrite ||
                  command == Command::WaitDI) {
      allowed.insert("channel");
      ratio_ = Integer(p, "channel", 0, 65535);
    }
    if constexpr (command == Command::IoRead) {
      allowed.insert("kind");
      name_ = p.count("kind") ? Get<std::string>(p, "kind") : "di";
      if (name_ != "di" && name_ != "do")
        throw std::invalid_argument("invalid IO kind");
    }
    if constexpr (command == Command::IoWrite || command == Command::WaitDI) {
      allowed.insert("value");
      value_ = Get<bool>(p, "value");
    }
    if constexpr (command == Command::WaitDI) {
      allowed.insert("timeout_ms");
      wait_timeout_ms_ = Integer(p, "timeout_ms", 1, 3600000);
    }
    for (const auto& kv : p)
      if (!allowed.count(kv.first))
        throw std::invalid_argument("unknown parameter: " + kv.first);
    return graph::Status::Ok();
  }
  graph::Status Prepare(graph::NodeContext&) override
  {
    const auto closed = CloseConnection();
    if (!closed.IsOk()) return closed;
    auto connection = RobotConnection::Create(resource_, grpc_);
    if (!connection.ok())
      return connection.status();
    auto client = connection->CreateClient();
    connection_ = std::move(connection).value();
    client_ = std::move(client);
    return graph::Status::Ok();
  }
  graph::Status Pause(graph::PauseMode, graph::NodeContext&) override
  { return connection_ ? connection_->Pause() : graph::Status::Ok(); }
  graph::Status Resume(graph::NodeContext&) override
  { return connection_ ? connection_->Resume() : graph::Status::Ok(); }
  graph::Status Stop(graph::StopReason, graph::NodeContext&) override
  { return CloseConnection(); }
  graph::Status HandleData(graph::PortId,
                           const graph::BufferPtr& input,
                           graph::NodeContext&     ctx,
                           graph::OutputEmitter&   out) override
  {
    if (!client_)
      return graph::Status::Error(graph::StatusCode::kFailedPrecondition,
                                  "robot node has not been prepared");
    if (ctx.cancellation() && ctx.cancellation()->IsCancelled())
      return graph::Status::Error(graph::StatusCode::kCancelled,
                                  "node cancelled");
    auto checkpoint = Checkpoint(ctx);
    if (!checkpoint.IsOk())
      return checkpoint;
    client_->SetDeadline(ExecutionDeadline(ctx));
    client_->SetCancellation(
      [token = ctx.cancellation()] { return token && token->IsCancelled(); });
    struct Reset
    {
      robot_client::RobotClient& c;
      ~Reset()
      {
        c.SetCancellation(nullptr);
      }
    } reset{*client_};
    robot_client::Status s;
    graph::Buffer        b = *input;
    if (!input_target_.empty()) {
      const auto* value  = std::any_cast<ParameterValue>(&input->payload);
      const auto* object = value ? value->GetIf<ParameterMap>() : nullptr;
      if (!object || !object->count(input_target_))
        return graph::Status::Error(graph::StatusCode::kInvalidArgument,
                                    "missing input target field: " +
                                      input_target_);
      ParameterMap parameters{{"target", object->at(input_target_)}};
      if constexpr (command == Command::MoveJ) {
        joints_.Clear();
        for (const auto& value :
             Get<graph::ParameterArray>(parameters, "target"))
          joints_.add_degrees(Number(value));
      }
      else
        target_ = Cartesian(parameters, "target");
    }
    if constexpr (command == Command::MoveJ) {
      robot::v1::MoveJRequest motion;
      auto* target = motion.mutable_target();
      *target->mutable_position() = joints_;
      target->set_tool_name(tool_);
      target->set_work_object_name(work_object_);
      auto* profile = motion.mutable_profile();
      profile->set_speed_percent(speed_);
      profile->set_blend(blend_);
      s = client_->MoveJ(std::move(motion));
    }
    if constexpr (command == Command::MoveL || command == Command::MoveC) {
      std::conditional_t<command == Command::MoveL,
                         robot::v1::MoveLRequest, robot::v1::MoveCRequest> motion;
      auto* profile = motion.mutable_profile();
      profile->set_speed_mm_per_second(speed_);
      profile->set_blend_mm(blend_);
      if constexpr (command == Command::MoveL) {
        SetCartesianTarget(motion.mutable_target(), target_);
        s = client_->MoveL(std::move(motion));
      } else {
        SetCartesianTarget(motion.mutable_via(), via_);
        SetCartesianTarget(motion.mutable_end(), target_);
        s = client_->MoveC(std::move(motion));
      }
    }
    if constexpr (command == Command::Hold)
      s = client_->Hold();
    if constexpr (command == Command::Resume)
      s = client_->Resume();
    if constexpr (command == Command::Stop)
      s = client_->Stop(ratio_);
    if constexpr (command == Command::ClearFault)
      s = client_->ClearFault();
    if constexpr (command == Command::SetSpeed)
      s = client_->SetSpeed(ratio_);
    if constexpr (command == Command::RunProgram)
      s = client_->RunProgram(name_);
    if constexpr (command == Command::IoWrite)
      s = client_->WriteDO(ratio_, value_);
    if constexpr (command == Command::WaitDI) {
      const auto deadline = std::min(
        ExecutionDeadline(ctx), std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(wait_timeout_ms_));
      client_->SetDeadline(deadline);
      for (;;) {
        auto ready = Checkpoint(ctx);
        if (!ready.IsOk())
          return ready;
        auto state = client_->ReadDI(ratio_);
        if (!state.ok())
          return ToGraph(state.status());
        if (state.value() == value_)
          break;
        if (std::chrono::steady_clock::now() >= deadline)
          return graph::Status::Error(graph::StatusCode::kDeadlineExceeded,
                                      "DI condition timed out");
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    }
    if constexpr (command == Command::IoRead) {
      auto r =
        name_ == "di" ? client_->ReadDI(ratio_) : client_->ReadDO(ratio_);
      if (!r.ok())
        return ToGraph(r.status());
      b.payload = ParameterValue(r.value());
      b.type_id = "robot.DigitalValue";
    }
    if constexpr (command == Command::ReadAlarms) {
      auto r = client_->ReadAlarms();
      if (!r.ok())
        return ToGraph(r.status());
      graph::ParameterArray a;
      for (const auto& alarm : r->alarms())
        a.emplace_back(ParameterMap{{"code", alarm.code()},
                                    {"severity", alarm.severity()},
                                    {"message", alarm.message()}});
      b.payload = ParameterValue(std::move(a));
      b.type_id = "robot.Alarms";
    }
    if (!s.IsOk())
      return ToGraph(s);
    return out.Push(1, graph::MakeBuffer(std::move(b)));
  }

private:
  graph::Status CloseConnection()
  {
    client_.reset();
    if (!connection_) return graph::Status::Ok();
    const auto status = connection_->Close();
    connection_.reset();
    return status;
  }
  void SetCartesianTarget(robot::v1::CartesianTarget* target,
                          const robot::v1::CartesianPose& pose) const
  {
    *target->mutable_pose() = pose;
    target->set_tool_name(tool_);
    target->set_work_object_name(work_object_);
  }

  std::optional<RobotConnection>              connection_;
  std::unique_ptr<robot_client::RobotClient> client_;
  RobotGrpcConfig                            grpc_;
  robot::v1::JointPosition                   joints_;
  robot::v1::CartesianPose                   via_, target_;
  int                                        speed_ = 10, ratio_ = 0;
  double                                     blend_ = 0;
  bool                                       value_ = false;
  std::string name_, input_target_, tool_, work_object_, resource_;
  int         wait_timeout_ms_ = 1000;
};
}  // namespace hf_nodes
