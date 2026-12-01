#include "graph/runtime/workflow_runtime.h"
#include "graph/plugin/plugin_loader.h"
#include <any>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>

namespace {
class PrintSink final : public graph::Node {
 public:
  graph::Status HandleData(graph::PortId,
                           const graph::BufferPtr& buffer,
                           graph::NodeContext&,
                           graph::OutputEmitter&) override {
    const auto* text = std::any_cast<std::string>(&buffer->payload);
    if (!text)
      return graph::Status::Error(graph::StatusCode::kInvalidArgument,
                                  "sink expects text");
    std::cout << "cpp SDK output: " << *text << '\n';
    return graph::Status::Ok();
  }
  graph::Status HandleEvent(graph::PortId,
                            const graph::Event& event,
                            graph::NodeContext&,
                            graph::OutputEmitter&) override {
    if (event.type == graph::EventType::kEos)
      std::cout << "cpp SDK output: EOS\n";
    return graph::Status::Ok();
  }
};
}  // namespace

int main(int argc, char** argv) {
  if (argc > 2) {
    std::cerr << "usage: graph_cpp_sdk_example [plugin.so]\n";
    return 2;
  }
  using namespace graph;
  const auto plugin_path = argc == 2
                               ? std::filesystem::path(argv[1])
                               : std::filesystem::path(argv[0]).parent_path() /
                                     "libgraph_cpp_sdk_plugin.so";
  GraphController controller;
  if (!controller.registry().Register("demo.cpp.sink", [] {
        return std::make_unique<PrintSink>();
      }).IsOk())
    return 1;
  PluginLoader loader(controller.registry());
  if (const auto load_status = loader.LoadCpp(plugin_path.string());
      !load_status.IsOk()) {
    std::cerr << "load C++ plugin failed: " << load_status.Message() << '\n';
    return 1;
  }
  GraphSpec spec;
  spec.schema_version = 1;
  spec.workflow_id = "cpp-sdk-example";
  NodeSpec node;
  node.node_id = "hello";
  node.type_name = "demo.cpp.hello";
  node.execution_mode = ExecutionMode::kStreaming;
  node.parameters.emplace("prefix", "cpp: ");
  node.parameters.emplace("uppercase", true);
  NodeSpec sink;
  sink.node_id = "sink";
  sink.type_name = "demo.cpp.sink";
  sink.execution_mode = ExecutionMode::kStreaming;
  sink.dependencies.push_back({"hello", DependencyCondition::kStarted});
  spec.nodes = {node, sink};
  EdgeSpec edge;
  edge.source = {"hello", "out"};
  edge.target = {"sink", "in"};
  edge.caps.types = {"text/plain"};
  spec.edges.push_back(edge);
  CompletionCondition completion;
  completion.kind = CompletionKind::kTaskVerified;
  completion.task_ids = {"sink"};
  spec.completion.conditions.push_back(completion);
  auto workflow_result = controller.Create(std::move(spec));
  if (!workflow_result.ok()) {
    std::cerr << "create workflow failed: "
              << workflow_result.status().Message() << '\n';
    return 1;
  }
  auto workflow = std::move(workflow_result).value();
  if (const auto start_status = workflow->Start(); !start_status.IsOk()) {
    std::cerr << "start workflow failed: " << start_status.Message() << '\n';
    return 1;
  }
  Buffer buffer;
  buffer.type_id = "text/plain";
  buffer.payload = std::string("hello cpp sdk");
  const auto data_result = workflow->PushBuffer(
      "hello", "in", MakeBuffer(std::move(buffer)),
      std::chrono::steady_clock::now() + std::chrono::seconds(1));
  if (data_result.disposition != PushDisposition::kAccepted) {
    std::cerr << "push data failed: " << data_result.status.Message() << '\n';
    return 1;
  }
  if (const auto pause_status = workflow->Pause(PauseMode::kQuiesce);
      !pause_status.IsOk()) {
    std::cerr << "pause workflow failed: " << pause_status.Message() << '\n';
    return 1;
  }
  if (const auto resume_status = workflow->Resume(); !resume_status.IsOk()) {
    std::cerr << "resume workflow failed: " << resume_status.Message() << '\n';
    return 1;
  }
  Event close_event;
  close_event.type = EventType::kEos;
  const auto close_result = workflow->SendEvent(
      "hello", "in", close_event,
      std::chrono::steady_clock::now() + std::chrono::seconds(1));
  if (close_result.disposition != PushDisposition::kAccepted) {
    std::cerr << "push close failed: " << close_result.status.Message() << '\n';
    return 1;
  }
  const auto status = workflow->Wait(std::chrono::steady_clock::now() +
                                     std::chrono::seconds(2));
  workflow->Stop(StopReason::kCompleted);
  if (!status.IsOk()) {
    std::cerr << "workflow failed: " << status.Message() << '\n';
    return 1;
  }
  return 0;
}
