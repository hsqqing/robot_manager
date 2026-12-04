#include <chrono>
#include <filesystem>
#include <future>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "graph/plugin/plugin_loader.h"
#include "graph/runtime/workflow_runtime.h"

namespace {

void Require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error(message);
}

void Check(const graph::Status& status) {
  Require(status.IsOk(), status.Message());
}

class CancellableContext final : public graph::NodeContext {
 public:
  graph::CancellationToken* cancellation() noexcept override { return &cancel; }
  graph::CancellationToken cancel;
};

std::unique_ptr<graph::Node> ConfigureNode(
    graph::NodeRegistry& registry, const std::string& endpoint,
    const std::string& robot_id, const char* type, graph::ParameterMap params,
    int io_timeout_ms = 1000, graph::ParameterMap grpc_options = {}) {
  auto node = registry.Create(type);
  Check(node.status());
  grpc_options.emplace("endpoint", endpoint);
  grpc_options.emplace("robot_id", robot_id);
  grpc_options.emplace("io_timeout_ms", io_timeout_ms);
  params.emplace("grpc", std::move(grpc_options));
  Check((*node)->Configure(params));
  return std::move(node).value();
}

bool ReadMoving(graph::Node& source, graph::NodeContext& context) {
  bool moving = false;
  graph::OutputEmitter output(
      [&](graph::PortId, graph::BufferPtr buffer) {
        const auto& payload = std::any_cast<const graph::ParameterValue&>(buffer->payload);
        const auto& fields = std::get<graph::ParameterMap>(payload.storage());
        moving = std::get<bool>(fields.at("moving").storage());
        return graph::Status::Ok();
      },
      [](graph::PortId, const graph::Event&) { return graph::Status::Ok(); });
  Check(source.Produce(context, output));
  return moving;
}

void CheckGrpcOptions(graph::NodeRegistry& registry,
                      const std::string& endpoint,
                      const std::string& robot_id) {
  const graph::ParameterMap invalid_options[] = {
      {{"lease_ttl_ms", 299}},
      {{"lease_renew_ms", 0}},
      {{"lease_ttl_ms", 300}, {"lease_renew_ms", 101}},
      {{"move_timeout_ms", 0}},
      {{"move_timeout_ms", 3600001}},
      {{"robot_id", ""}},
      {{"unknown", 1}},
  };
  for (auto options : invalid_options) {
    options.emplace("endpoint", endpoint);
    options.emplace("robot_id", robot_id);
    auto node = registry.Create("read_state");
    Check(node.status());
    const auto status = (*node)->Configure(
        {{"samples", 1}, {"grpc", std::move(options)}});
    Require(status.Code() == graph::StatusCode::kInvalidArgument &&
                !status.Message().empty(),
            "invalid connection options were accepted without a diagnostic");
  }
  graph::NodeContext context;
  auto valid = ConfigureNode(registry, endpoint, robot_id, "read_state",
                             {{"samples", 1}}, 1000,
                             {{"lease_ttl_ms", 300}, {"lease_renew_ms", 100},
                              {"move_timeout_ms", 3600000}});
  Check(valid->Prepare(context));
}

void CheckResourceSharing(graph::NodeRegistry& registry,
                          const std::string& endpoint,
                          const std::string& robot_id) {
  graph::NodeContext context;
  std::vector<std::unique_ptr<graph::Node>> nodes;
  std::vector<std::future<graph::Status>> preparations;
  for (int i = 0; i < 8; ++i) {
    const bool source = i % 2 == 0;
    nodes.push_back(ConfigureNode(
        registry, endpoint, robot_id, source ? "read_state" : "read_alarms",
        source ? graph::ParameterMap{{"samples", 1}} : graph::ParameterMap{}));
    auto* node = nodes.back().get();
    preparations.push_back(std::async(std::launch::async, [node, &context] {
      return node->Prepare(context);
    }));
  }
  for (auto& preparation : preparations) Check(preparation.get());
  Check(nodes.front()->Prepare(context));

  auto different_robot = ConfigureNode(
      registry, endpoint, robot_id, "read_state", {{"samples", 1}}, 1000,
      {{"robot_id", "conflicting-robot"}});
  Require(!different_robot->Prepare(context).IsOk(),
          "a shared resource accepted a conflicting robot identity");
  auto different_lease = ConfigureNode(
      registry, endpoint, robot_id, "read_state", {{"samples", 1}}, 1000,
      {{"lease_ttl_ms", 6000}});
  Require(!different_lease->Prepare(context).IsOk(),
          "a shared resource accepted conflicting lease settings");

  auto other = ConfigureNode(registry, endpoint, robot_id, "read_state",
                             {{"samples", 1}, {"resource", "other_robot"}});
  Require(other->Prepare(context).Code() == graph::StatusCode::kAlreadyExists,
          "independent resources unexpectedly shared a control lease");

  // Each Stop releases one user. A remaining user keeps the lease alive.
  while (nodes.size() > 1) {
    Check(nodes.back()->Stop(graph::StopReason::kCompleted, context));
    nodes.pop_back();
    Require(other->Prepare(context).Code() == graph::StatusCode::kAlreadyExists,
            "stopping one node released another node's shared lease");
  }
  // The remaining node was never started. Its destructor must still clean up.
  nodes.clear();
  Check(other->Prepare(context));
  Check(other->Prepare(context));
  Check(other->Stop(graph::StopReason::kCompleted, context));
  other.reset();

  auto retry = ConfigureNode(registry, endpoint, robot_id, "read_state", {{"samples", 1}});
  Check(retry->Prepare(context));
}

void CheckNodeControls(graph::NodeRegistry& registry,
                       const std::string& endpoint,
                       const std::string& robot_id) {
  graph::NodeContext context;
  auto writer = ConfigureNode(registry, endpoint, robot_id, "io_write",
                              {{"channel", 7}, {"value", false}});
  auto keeper = ConfigureNode(registry, endpoint, robot_id, "read_state", {{"samples", 1}});
  auto resume_command = ConfigureNode(registry, endpoint, robot_id, "resume", {});
  auto stop_command = ConfigureNode(registry, endpoint, robot_id, "stop", {{"mode", 0}});
  Check(writer->Prepare(context));
  Check(keeper->Prepare(context));
  Check(resume_command->Prepare(context));
  Check(stop_command->Prepare(context));
  graph::Buffer input;
  input.type_id = "test.trigger";
  input.payload = graph::ParameterValue(graph::ParameterMap{});
  const auto trigger = graph::MakeBuffer(std::move(input));
  int emitted = 0;
  graph::OutputEmitter output([&](graph::PortId, graph::BufferPtr) {
    ++emitted;
    return graph::Status::Ok();
  });
  graph::OutputEmitter control_output([](graph::PortId, graph::BufferPtr) {
    return graph::Status::Ok();
  });
  Check(writer->Pause(graph::PauseMode::kSafeHold, context));
  Check(keeper->Pause(graph::PauseMode::kSafeHold, context));
  auto pending = std::async(std::launch::async, [&] {
    return writer->HandleData(1, trigger, context, output);
  });
  Require(pending.wait_for(std::chrono::milliseconds(50)) == std::future_status::timeout,
          "node pause did not hold its prepared command");
  Require(resume_command->HandleData(1, trigger, context, control_output).Code() ==
              graph::StatusCode::kFailedPrecondition,
          "explicit resume bypassed native node pause owners");
  Check(stop_command->HandleData(1, trigger, context, control_output));
  Require(pending.wait_for(std::chrono::milliseconds(50)) == std::future_status::timeout,
          "explicit stop cleared the native pause gate");
  Check(writer->Resume(context));
  Require(pending.wait_for(std::chrono::milliseconds(50)) == std::future_status::timeout,
          "resuming one node bypassed another node's pause ownership");
  Check(keeper->Resume(context));
  Check(pending.get());
  Require(emitted == 1, "resumed node did not complete");
  Check(writer->Stop(graph::StopReason::kCompleted, context));
  ReadMoving(*keeper, context);
}

void CheckMotionCancellation(graph::NodeRegistry& registry,
                             const std::string& endpoint,
                             const std::string& robot_id) {
  CancellableContext motion_context;
  graph::NodeContext observer_context;
  auto observer = ConfigureNode(registry, endpoint, robot_id, "read_state", {{"samples", 1}});
  auto motion = ConfigureNode(
      registry, endpoint, robot_id, "move_l",
      {{"target", graph::ParameterArray{1.0, 1.0, 1.0, 0.0, 0.0, 0.0}},
       {"profile", graph::ParameterMap{{"speed_mm_per_second", 10}}}});
  Check(observer->Prepare(observer_context));
  Check(motion->Prepare(motion_context));
  graph::Buffer input;
  input.type_id = "test.trigger";
  input.payload = graph::ParameterValue(graph::ParameterMap{});
  const auto trigger = graph::MakeBuffer(std::move(input));
  graph::OutputEmitter output([](graph::PortId, graph::BufferPtr) {
    return graph::Status::Ok();
  });
  auto running = std::async(std::launch::async, [&] {
    return motion->HandleData(1, trigger, motion_context, output);
  });
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  bool observed_motion = false;
  while (std::chrono::steady_clock::now() < deadline) {
    if (ReadMoving(*observer, observer_context)) {
      observed_motion = true;
      break;
    }
    if (running.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  motion_context.cancel.Cancel();
  const auto result = running.get();
  Require(observed_motion, "mock motion completed before cancellation could be tested");
  Require(result.Code() == graph::StatusCode::kCancelled,
          "cancelled motion did not report cancellation: " + result.Message());
  const auto stopped_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  while (ReadMoving(*observer, observer_context)) {
    Require(std::chrono::steady_clock::now() < stopped_deadline,
            "cancelled motion continued after the node callback returned");
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  Check(motion->Stop(graph::StopReason::kCancelled, motion_context));
  ReadMoving(*observer, observer_context);
}

void CheckWorkflow(graph::NodeRegistry& registry, const std::string& endpoint,
                   const std::string& robot_id) {
  graph::MessageBus bus;
  graph::GraphController controller(registry, bus);
  graph::GraphSpec spec;
  spec.schema_version = 1;
  spec.workflow_id = "robot-state-workflow";
  graph::NodeSpec source;
  source.node_id = "state";
  source.type_name = "read_state";
  source.execution_mode = graph::ExecutionMode::kStreaming;
  source.parameters = {{"samples", 1},
                       {"grpc", graph::ParameterMap{{"endpoint", endpoint},
                                                    {"robot_id", robot_id}}}};
  spec.nodes.push_back(source);
  graph::CompletionCondition completed;
  completed.kind = graph::CompletionKind::kAllRequiredEndOfStream;
  completed.terminal_ports = {"state.out"};
  spec.completion.conditions.push_back(completed);
  auto created = controller.Create(spec);
  Check(created.status());
  auto workflow = std::move(created).value();
  Check(workflow->Start());
  Check(workflow->Wait(std::chrono::steady_clock::now() + std::chrono::seconds(3)));
  Check(workflow->Stop(graph::StopReason::kCompleted));
  workflow.reset();

  source.node_id = "competing";
  source.parameters.emplace("resource", "competing_robot");
  spec.nodes.push_back(source);
  auto failed = controller.Create(spec);
  Check(failed.status());
  auto incomplete = std::move(failed).value();
  Require(incomplete->Start().Code() == graph::StatusCode::kAlreadyExists,
          "workflow with conflicting resources unexpectedly started");
  incomplete.reset();
  graph::NodeContext context;
  auto probe = ConfigureNode(registry, endpoint, robot_id, "read_state",
                             {{"samples", 1}, {"resource", "cleanup_probe"}});
  Check(probe->Prepare(context));
}

void CheckRuntimeLifetime(const std::string& endpoint,
                          const std::string& robot_id,
                          const std::filesystem::path& plugin) {
  graph::NodeContext context;
  graph::NodeRegistry registry;
  graph::PluginLoader loader(registry);
  Check(loader.Load(plugin.string(), "read_state", "1.0.0"));
  auto node = ConfigureNode(registry, endpoint, robot_id, "read_state", {{"samples", 1}});
  Check(node->Prepare(context));
  Check(loader.Unload(plugin.string()));
  ReadMoving(*node, context);
  node.reset();
  Check(loader.Load(plugin.string(), "read_state", "1.0.0"));
  auto next = ConfigureNode(registry, endpoint, robot_id, "read_state",
                            {{"samples", 1}, {"resource", "reloaded_robot"}});
  Check(next->Prepare(context));
}

void Run(const std::string& endpoint, const std::string& robot_id,
         int count, char** plugin_paths) {
  bool checked_lifetime = false;
  for (int i = 0; i < count; ++i) {
    const std::filesystem::path path = plugin_paths[i];
    if (path.stem() == "read_state") {
      CheckRuntimeLifetime(endpoint, robot_id, path);
      checked_lifetime = true;
      break;
    }
  }
  Require(checked_lifetime, "read_state plugin is required for lifecycle checks");

  graph::NodeRegistry registry;
  graph::PluginLoader loader(registry);
  for (int i = 0; i < count; ++i) {
    const std::filesystem::path path = plugin_paths[i];
    const std::string name = path.stem();
    Check(loader.Load(path, name, path.parent_path().filename()));
    Require(registry.Has(name), name + " did not register its node");
  }
  CheckGrpcOptions(registry, endpoint, robot_id);
  CheckResourceSharing(registry, endpoint, robot_id);
  CheckNodeControls(registry, endpoint, robot_id);
  CheckMotionCancellation(registry, endpoint, robot_id);
  CheckWorkflow(registry, endpoint, robot_id);

  graph::NodeContext ctx;
  auto prepare = [&](const char* type, graph::ParameterMap params,
                     int io_timeout_ms = 1000) {
    auto node = ConfigureNode(registry, endpoint, robot_id, type, std::move(params), io_timeout_ms);
    Check(node->Prepare(ctx));
    return node;
  };
  graph::BufferPtr result;
  int buffers = 0, eos = 0;
  graph::OutputEmitter out(
      [&](graph::PortId port, graph::BufferPtr buffer) {
        Require(port == 1, "unexpected output port");
        result = std::move(buffer);
        ++buffers;
        return graph::Status::Ok();
      },
      [&](graph::PortId port, const graph::Event& event) {
        Require(port == 1 && event.type == graph::EventType::kEos,
                "unexpected source event");
        ++eos;
        return graph::Status::Ok();
      });

  auto source = prepare("read_state", {{"samples", 1}});
  Check(source->Produce(ctx, out));
  Require(buffers == 1 && eos == 1 && result->type_id == "robot.RobotSnapshot" &&
              result->stream_id == "robot/state/pose" && result->timestamp_ns > 0,
          "unexpected snapshot stream");
  const auto snapshot = result;
  auto state_fields = [&]() -> const graph::ParameterMap& {
    const auto& payload = std::any_cast<const graph::ParameterValue&>(result->payload);
    return std::get<graph::ParameterMap>(payload.storage());
  };
  const auto& fields = state_fields();
  Require(std::get<bool>(fields.at("connected").storage()) &&
              std::get<graph::ParameterArray>(fields.at("joints").storage()).size() == 6,
          "unexpected mock robot state");

  auto activate = [&](const char* type, graph::ParameterMap params) {
    auto node = prepare(type, std::move(params));
    const int before = buffers;
    const auto status = node->HandleData(1, snapshot, ctx, out);
    Require(status.IsOk(), std::string(type) + ": " + status.Message());
    Require(buffers == before + 1, std::string(type) + " did not emit one buffer");
  };
  activate("hold", {});
  auto paused_write = prepare("io_write", {{"channel", 7}, {"value", true}}, 80);
  const auto paused_status = paused_write->HandleData(1, snapshot, ctx, out);
  Require(paused_status.Code() == graph::StatusCode::kDeadlineExceeded,
          "a write from a different node did not time out during idle hold");
  activate("resume", {});
  auto read_do = [&] {
    activate("io_read", {{"channel", 7}, {"kind", "do"}});
    Require(result->type_id == "robot.DigitalValue", "unexpected io_read type");
    const auto& value = std::any_cast<const graph::ParameterValue&>(result->payload);
    return std::get<bool>(value.storage());
  };
  Require(!read_do(), "the timed-out write changed the digital output");
  auto writer = prepare("io_write", {{"channel", 7}, {"value", true}});
  Check(writer->HandleData(1, snapshot, ctx, out));
  Require(writer->HandleData(1, snapshot, ctx, out).Code() ==
              graph::StatusCode::kFailedPrecondition,
          "io_write accepted two activations");
  Require(read_do(), "the write after resume was not visible to io_read");
  auto denied = prepare("io_write", {{"channel", 8}, {"value", true}});
  const int before_denial = buffers;
  Require(denied->HandleData(1, snapshot, ctx, out).Code() ==
              graph::StatusCode::kPermissionDenied && buffers == before_denial,
          "a write outside the server allowlist did not propagate the denial");

  activate("wait_di", {{"channel", 7}, {"value", false}, {"timeout_ms", 1000}});
  activate("set_speed", {{"ratio", 12}});
  activate("clear_fault", {});
  activate("read_alarms", {});
  const auto& alarms = std::any_cast<const graph::ParameterValue&>(result->payload);
  Require(result->type_id == "robot.Alarms" &&
              std::get<graph::ParameterArray>(alarms.storage()).empty(),
          "unexpected alarms on the mock robot");

  // The mock program runs for 150 ms. Both loading and execution must finish
  // before the next motion node can activate.
  auto before_program = std::chrono::steady_clock::now();
  activate("run_program", {{"name", "plugin-test"}});
  Require(std::chrono::steady_clock::now() - before_program >=
              std::chrono::milliseconds(100),
          "run_program returned before the mock program completed");
  auto check_position = [&](const char* field, const graph::ParameterArray& target) {
    Check(source->Produce(ctx, out));
    const auto& state = state_fields();
    Require(!std::get<bool>(state.at("moving").storage()),
            "motion node returned while the mock robot was moving");
    const auto& actual = std::get<graph::ParameterArray>(state.at(field).storage());
    Require(actual.size() == target.size(), "incorrect coordinate count");
    for (std::size_t i = 0; i < actual.size(); ++i) {
      Require(std::get<double>(actual[i].storage()) == std::get<double>(target[i].storage()),
              std::string("incorrect ") + field + " coordinate " + std::to_string(i));
    }
  };
  const graph::ParameterArray joints{1.25, 2.25, 3.25, 4.25, 5.25, 6.25};
  activate("move_j", {{"target", joints}, {"profile", graph::ParameterMap{{"speed_percent", 5}}}});
  check_position("joints", joints);
  const graph::ParameterMap speed{{"speed_mm_per_second", 10}};
  const graph::ParameterArray linear{7.5, 2.5, 4.5, 3.5, 9.5, 8.5};
  activate("move_l", {{"target", linear}, {"profile", speed}});
  check_position("pose", linear);
  const graph::ParameterArray end{-3.5, -5.5, -1.5, -6.5, -2.5, -4.5};
  activate("move_c", {{"via", joints}, {"target", end}, {"profile", speed}});
  check_position("pose", end);
  activate("stop", {{"mode", 0}});

}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 4) return 2;
  try {
    Run(argv[1], argv[2], argc - 3, argv + 3);
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
