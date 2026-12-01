#include "graph/plugin/node_registry.h"
#include "graph/runtime/workflow_runtime.h"
#include <any>
#include <atomic>
#include <cctype>
#include <chrono>
#include <iostream>
#include <memory>
#include <string>

namespace {
using namespace graph;

// Only HandleData is required; every other Node callback has a framework
// default. UppercaseNode just maps parameters in Configure and processes
// buffers; EOS reaches the printer without any event-forwarding code.
class UppercaseNode final : public Node
{
public:
  Status Configure(const ParameterMap& parameters) override
  {
    const auto iterator = parameters.find("prefix");
    if (iterator != parameters.end()) {
      const auto* prefix = iterator->second.GetIf<std::string>();
      if (!prefix)
        return Status::Error(StatusCode::kInvalidArgument,
                             "prefix must be a string");
      prefix_ = *prefix;
    }
    return Status::Ok();
  }

  Status HandleData(PortId,
                    const BufferPtr& buffer,
                    NodeContext&,
                    OutputEmitter& outputs) override
  {
    const auto* input = std::any_cast<std::string>(&buffer->payload);
    if (!input)
      return Status::Error(StatusCode::kInvalidArgument,
                           "uppercase expects string payload");
    std::string output = prefix_ + *input;
    for (auto& character : output)
      character =
        static_cast<char>(std::toupper(static_cast<unsigned char>(character)));
    Buffer output_buffer  = *buffer;
    output_buffer.payload = std::move(output);
    return outputs.Push(1, MakeBuffer(std::move(output_buffer)));
  }

private:
  std::string prefix_;
};

class PrintNode final : public Node
{
public:
  explicit PrintNode(std::atomic<int>* received)
    : received_(received)
  {}

  Status HandleData(PortId,
                    const BufferPtr& buffer,
                    NodeContext&,
                    OutputEmitter&) override
  {
    const auto* text = std::any_cast<std::string>(&buffer->payload);
    if (!text)
      return Status::Error(StatusCode::kInvalidArgument,
                           "printer expects string payload");
    std::cout << "printer: " << *text << '\n';
    ++*received_;
    return Status::Ok();
  }

  Status HandleEvent(PortId,
                     const Event& event,
                     NodeContext&,
                     OutputEmitter&) override
  {
    if (event.type == EventType::kEos) std::cout << "printer: end of stream\n";
    return Status::Ok();
  }

private:
  std::atomic<int>* received_;
};
}   // namespace

int main()
{
  using namespace graph;
  using namespace std::chrono_literals;
  NodeRegistry     registry;
  std::atomic<int> received{0};
  NodeDescriptor   uppercase_descriptor;
  uppercase_descriptor.type_name = "demo.uppercase";
  uppercase_descriptor.description =
    "Uppercases incoming text and prepends an optional prefix";
  uppercase_descriptor.supported_modes = {ExecutionMode::kStreaming};
  uppercase_descriptor.inputs.push_back({"in", true, Caps{{"text/plain"}}});
  uppercase_descriptor.outputs.push_back({"out", Caps{{"text/plain"}}});
  uppercase_descriptor.parameters.push_back(
    {"prefix",
     ParameterKind::kString,
     false,
     std::string(""),
     "Text prepended to the uppercased payload"});
  if (!registry
         .Register(std::move(uppercase_descriptor),
                   [] { return std::make_unique<UppercaseNode>(); })
         .IsOk())
    return 1;
  NodeDescriptor printer_descriptor;
  printer_descriptor.type_name = "demo.printer";
  printer_descriptor.description =
    "Prints incoming text buffers to stdout and counts them";
  printer_descriptor.supported_modes = {ExecutionMode::kStreaming};
  printer_descriptor.inputs.push_back({"in", true, Caps{{"text/plain"}}});
  if (!registry
         .Register(std::move(printer_descriptor),
                   [&] { return std::make_unique<PrintNode>(&received); })
         .IsOk())
    return 1;

  MessageBus bus;
  auto       subscription = bus.Subscribe(
    "workflow/state", SubscriptionOptions{}, [](const Message& message) {
      const auto state = message.attributes.find("state");
      if (state != message.attributes.end())
        std::cout << "workflow state: " << *state->second.GetIf<std::string>()
                  << '\n';
    });
  if (!subscription.ok()) return 1;

  GraphSpec spec;
  spec.schema_version = 1;
  spec.workflow_id    = "runtime-example";
  NodeSpec uppercase;
  uppercase.node_id        = "uppercase";
  uppercase.type_name      = "demo.uppercase";
  uppercase.execution_mode = ExecutionMode::kStreaming;
  uppercase.parameters.emplace("prefix", "result: ");
  NodeSpec printer;
  printer.node_id        = "printer";
  printer.type_name      = "demo.printer";
  printer.execution_mode = ExecutionMode::kStreaming;
  printer.dependencies.push_back({"uppercase", DependencyCondition::kStarted});
  spec.nodes = {uppercase, printer};
  EdgeSpec edge;
  edge.source         = {"uppercase", "out"};
  edge.target         = {"printer", "in"};
  edge.caps.types     = {"text/plain"};
  edge.queue.capacity = 4;
  spec.edges.push_back(edge);
  CompletionCondition completion;
  completion.kind     = CompletionKind::kTaskVerified;
  completion.task_ids = {"printer"};
  spec.completion.conditions.push_back(completion);

  GraphController controller(registry, bus);
  auto            workflow_result = controller.Create(std::move(spec));
  if (!workflow_result.ok()) {
    std::cerr << workflow_result.status().Message() << '\n';
    return 1;
  }
  auto workflow = std::move(workflow_result).value();
  if (const auto status = workflow->Start(); !status.IsOk()) return 1;
  if (!workflow->Pause(PauseMode::kQuiesce).IsOk() ||
      !workflow->Resume().IsOk()) {
    std::cerr << "pause/resume failed\n";
    return 1;
  }

  Buffer input_buffer;
  input_buffer.type_id = "text/plain";
  input_buffer.payload = std::string("hello runtime");
  auto pushed = workflow->PushBuffer("uppercase",
                                     "in",
                                     MakeBuffer(std::move(input_buffer)),
                                     std::chrono::steady_clock::now() + 1s);
  if (pushed.disposition != PushDisposition::kAccepted) return 1;
  Event end_of_stream;
  end_of_stream.type = EventType::kEos;
  pushed             = workflow->SendEvent(
    "uppercase", "in", end_of_stream, std::chrono::steady_clock::now() + 1s);
  if (pushed.disposition != PushDisposition::kAccepted) return 1;
  if (!workflow->Wait(std::chrono::steady_clock::now() + 2s).IsOk()) return 1;
  workflow->Stop(StopReason::kCompleted);
  bus.Drain(std::chrono::steady_clock::now() + 1s);
  return received.load() == 1 ? 0 : 1;
}
