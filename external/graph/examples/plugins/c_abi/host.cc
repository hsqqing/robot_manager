#include "graph/runtime/workflow_runtime.h"
#include <any>
#include <chrono>
#include <filesystem>
#include <iostream>

namespace {
class PrintSink final : public graph::Node {
 public:
  graph::Status Configure(const graph::ParameterMap& parameters) override {
    return parameters.empty()
               ? graph::Status::Ok()
               : graph::Status::Error(graph::StatusCode::kInvalidArgument,
                                      "print sink accepts no parameters");
  }
  graph::Status Prepare(graph::NodeContext& context) override {
    return context.node_id() == "sink"
               ? graph::Status::Ok()
               : graph::Status::Error(graph::StatusCode::kFailedPrecondition,
                                      "unexpected sink context");
  }
  graph::Status HandleData(graph::PortId input_port_id,
                           const graph::BufferPtr& buffer,
                           graph::NodeContext&,
                           graph::OutputEmitter&) override {
    if (input_port_id == graph::kInvalidPortId || !buffer)
      return graph::Status::Error(graph::StatusCode::kInvalidArgument,
                                  "invalid sink buffer");
    const auto* text = std::any_cast<std::string>(&buffer->payload);
    if (!text)
      return graph::Status::Error(graph::StatusCode::kInvalidArgument,
                                  "sink expects UTF-8 text");
    std::cout << "C ABI plugin output: " << *text << '\n';
    return graph::Status::Ok();
  }
  graph::Status HandleEvent(graph::PortId,
                            const graph::Event& event,
                            graph::NodeContext&,
                            graph::OutputEmitter&) override {
    if (event.type == graph::EventType::kEos)
      std::cout << "C ABI plugin output: EOS\n";
    return graph::Status::Ok();
  }
};
}  // namespace

int main(int argc, char** argv) {
  if (argc > 2) {
    std::cerr << "usage: graph_c_abi_example [plugin.so]\n";
    return 2;
  }
  using namespace graph;
  const auto plugin_path = argc == 2
                               ? std::filesystem::path(argv[1])
                               : std::filesystem::path(argv[0]).parent_path() /
                                     "libgraph_c_abi_plugin.so";
  GraphSpec spec;
  spec.schema_version = 1;
  spec.workflow_id = "c-abi-example";
  spec.plugins = {plugin_path.string()};
  NodeSpec node;
  node.node_id = "echo";
  node.type_name = "demo.echo";
  node.execution_mode = ExecutionMode::kStreaming;
  node.parameters.emplace("prefix", "plugin: ");
  node.parameters.emplace("uppercase", true);
  NodeSpec sink;
  sink.node_id = "sink";
  sink.type_name = "demo.print_sink";
  sink.execution_mode = ExecutionMode::kStreaming;
  spec.nodes = {node, sink};
  EdgeSpec edge;
  edge.source = {"echo", "out"};
  edge.target = {"sink", "in"};
  edge.caps.types = {"text/plain"};
  spec.edges.push_back(edge);
  CompletionCondition completion;
  completion.kind = CompletionKind::kTaskVerified;
  completion.task_ids = {"sink"};
  spec.completion.conditions.push_back(completion);

  GraphController controller;
  if (!controller.registry()
           .Register("demo.print_sink", [] {
             return std::make_unique<PrintSink>();
           })
           .IsOk())
    return 1;
  auto workflow_result = controller.Create(std::move(spec));
  if (!workflow_result.ok()) return 1;
  auto workflow = std::move(workflow_result).value();
  if (!workflow->Start().IsOk()) return 1;
  Buffer buffer;
  buffer.type_id = "text/plain";
  buffer.payload = std::string("hello c abi");
  if (workflow->PushBuffer("echo", "in", MakeBuffer(std::move(buffer)),
                          std::chrono::steady_clock::now() +
                              std::chrono::seconds(1)).disposition !=
      PushDisposition::kAccepted)
    return 1;
  if (!workflow->Pause(PauseMode::kQuiesce).IsOk() ||
      !workflow->Resume().IsOk()) {
    std::cerr << "pause/resume failed\n";
    return 1;
  }
  Event close_event;
  close_event.type = EventType::kEos;
  workflow->SendEvent("echo", "in", close_event,
                      std::chrono::steady_clock::now() + std::chrono::seconds(1));
  const auto status = workflow->Wait(std::chrono::steady_clock::now() +
                                     std::chrono::seconds(2));
  workflow->Stop(StopReason::kCompleted);
  return status.IsOk() ? 0 : 1;
}
