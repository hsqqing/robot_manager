#include "graph/plugin/plugin_sdk.h"
#include <algorithm>
#include <any>
#include <cctype>
#include <iostream>

namespace {
class HelloNode final : public graph::Node
{
public:
  graph::Status Configure(const graph::ParameterMap& parameters) override
  {
    const auto prefix = parameters.find("prefix");
    if (prefix != parameters.end()) {
      const auto* value = prefix->second.GetIf<std::string>();
      if (!value)
        return graph::Status::Error(graph::StatusCode::kInvalidArgument,
                                    "prefix must be a string");
      prefix_ = *value;
    }
    const auto uppercase = parameters.find("uppercase");
    if (uppercase != parameters.end()) {
      const auto* value = uppercase->second.GetIf<bool>();
      if (!value)
        return graph::Status::Error(graph::StatusCode::kInvalidArgument,
                                    "uppercase must be a boolean");
      uppercase_ = *value;
    }
    std::cout << "cpp plugin: Configure\n";
    return graph::Status::Ok();
  }

  graph::Status Prepare(graph::NodeContext& context) override
  {
    workflow_id_ = context.workflow_id();
    node_id_     = context.node_id();
    prepared_    = true;
    std::cout << "cpp plugin: Prepare(" << workflow_id_ << "/" << node_id_
              << ")\n";
    return graph::Status::Ok();
  }

  graph::Status Start(graph::NodeContext&) override
  {
    if (!prepared_)
      return graph::Status::Error(graph::StatusCode::kFailedPrecondition,
                                  "node is not prepared");
    running_ = true;
    std::cout << "cpp plugin: Start\n";
    return graph::Status::Ok();
  }

  graph::Status HandleData(graph::PortId           input_port_id,
                           const graph::BufferPtr& buffer,
                           graph::NodeContext&,
                           graph::OutputEmitter& outputs) override
  {
    if (!running_ || paused_ || input_port_id == graph::kInvalidPortId)
      return graph::Status::Error(graph::StatusCode::kFailedPrecondition,
                                  "node cannot process data in current state");
    const auto* input = std::any_cast<std::string>(&buffer->payload);
    if (!input)
      return graph::Status::Error(graph::StatusCode::kInvalidArgument,
                                  "plugin expects a string payload");
    std::string text = prefix_ + *input;
    if (uppercase_)
      std::transform(
        text.begin(), text.end(), text.begin(), [](unsigned char character) {
          return static_cast<char>(std::toupper(character));
        });
    graph::Buffer output = *buffer;
    output.payload       = std::move(text);
    return outputs.Push(1, graph::MakeBuffer(std::move(output)));
  }

  graph::Status HandleEvent(graph::PortId       input_port_id,
                            const graph::Event& event,
                            graph::NodeContext&,
                            graph::OutputEmitter& outputs) override
  {
    if (!running_ || input_port_id == graph::kInvalidPortId)
      return graph::Status::Error(graph::StatusCode::kFailedPrecondition,
                                  "node cannot process events");
    return outputs.SendEvent(1, event);
  }

  graph::Status Pause(graph::PauseMode mode, graph::NodeContext&) override
  {
    if (!running_)
      return graph::Status::Error(graph::StatusCode::kFailedPrecondition,
                                  "node is not running");
    paused_ = true;
    std::cout << "cpp plugin: Pause(" << static_cast<int>(mode) << ")\n";
    return graph::Status::Ok();
  }

  graph::Status Resume(graph::NodeContext&) override
  {
    if (!paused_)
      return graph::Status::Error(graph::StatusCode::kFailedPrecondition,
                                  "node is not paused");
    paused_ = false;
    std::cout << "cpp plugin: Resume\n";
    return graph::Status::Ok();
  }

  graph::Status Stop(graph::StopReason reason, graph::NodeContext&) override
  {
    running_ = false;
    paused_  = false;
    std::cout << "cpp plugin: Stop(" << static_cast<int>(reason) << ")\n";
    return graph::Status::Ok();
  }

private:
  std::string prefix_;
  std::string workflow_id_;
  std::string node_id_;
  bool        uppercase_ = false;
  bool        prepared_  = false;
  bool        running_   = false;
  bool        paused_    = false;
};
}   // namespace

extern "C" GRAPH_PLUGIN_EXPORT graph::Status graph_cpp_plugin_register(
  graph::NodeRegistry& registry)
{
  graph::NodeDescriptor descriptor;
  descriptor.type_name = "demo.cpp.hello";
  descriptor.description =
    "Greets text buffers with a prefix and optional uppercasing";
  descriptor.supported_modes = {graph::ExecutionMode::kStreaming};
  descriptor.inputs.push_back({"in", true, graph::Caps{{"text/plain"}}});
  descriptor.outputs.push_back({"out", graph::Caps{{"text/plain"}}});
  descriptor.supported_pause_modes = {graph::PauseMode::kQuiesce};
  descriptor.parameters.push_back({"prefix",
                                   graph::ParameterKind::kString,
                                   false,
                                   std::string(""),
                                   "Text prepended to the payload"});
  descriptor.parameters.push_back(
    {"uppercase",
     graph::ParameterKind::kBoolean,
     false,
     true,
     "Convert the payload to uppercase when true"});
  return registry.Register(std::move(descriptor),
                           [] { return std::make_unique<HelloNode>(); });
}

extern "C" GRAPH_PLUGIN_EXPORT void graph_cpp_plugin_shutdown(
  graph::NodeRegistry&)
{}
