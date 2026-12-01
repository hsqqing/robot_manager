#include "graph/plugin/node_registry.h"
#include "graph/runtime/workflow_runtime.h"
#include "tests/support/test.h"
#include <any>
#include <atomic>
#include <chrono>

namespace {
class TransformNode final : public graph::Node
{
public:
  explicit TransformNode(std::atomic<int>* data_count,
                         std::atomic<int>* eos_count)
    : data_count_(data_count)
    , eos_count_(eos_count)
  {}

  graph::Status Configure(const graph::ParameterMap& parameters) override
  {
    const auto prefix = parameters.find("prefix");
    if (prefix == parameters.end()) return graph::Status::Ok();
    const auto* value = prefix->second.GetIf<std::string>();
    if (!value)
      return graph::Status::Error(graph::StatusCode::kInvalidArgument,
                                  "prefix must be string");
    prefix_ = *value;
    return graph::Status::Ok();
  }

  graph::Status Prepare(graph::NodeContext& context) override
  {
    return context.workflow_id() == "integration"
             ? graph::Status::Ok()
             : graph::Status::Error(graph::StatusCode::kFailedPrecondition,
                                    "unexpected graph id");
  }

  graph::Status Start(graph::NodeContext&) override
  {
    return graph::Status::Ok();
  }

  graph::Status HandleData(graph::PortId,
                           const graph::BufferPtr& buffer,
                           graph::NodeContext&,
                           graph::OutputEmitter& outputs) override
  {
    const auto* text = std::any_cast<std::string>(&buffer->payload);
    if (!text)
      return graph::Status::Error(graph::StatusCode::kInvalidArgument,
                                  "expected text payload");
    ++*data_count_;
    graph::Buffer output = *buffer;
    output.payload       = prefix_ + *text;
    return outputs.Push(1, graph::MakeBuffer(std::move(output)));
  }

  graph::Status HandleEvent(graph::PortId,
                            const graph::Event& event,
                            graph::NodeContext&,
                            graph::OutputEmitter& outputs) override
  {
    if (event.type == graph::EventType::kEos) ++*eos_count_;
    return outputs.SendEvent(1, event);
  }

  graph::Status Pause(graph::PauseMode, graph::NodeContext&) override
  {
    return graph::Status::Ok();
  }

  graph::Status Resume(graph::NodeContext&) override
  {
    return graph::Status::Ok();
  }

  graph::Status Stop(graph::StopReason, graph::NodeContext&) override
  {
    return graph::Status::Ok();
  }

private:
  std::atomic<int>* data_count_;
  std::atomic<int>* eos_count_;
  std::string       prefix_;
};

class SinkNode final : public graph::Node
{
public:
  explicit SinkNode(std::atomic<int>* data_count, std::atomic<int>* eos_count)
    : data_count_(data_count)
    , eos_count_(eos_count)
  {}

  graph::Status Configure(const graph::ParameterMap&) override
  {
    return graph::Status::Ok();
  }

  graph::Status Prepare(graph::NodeContext&) override
  {
    return graph::Status::Ok();
  }

  graph::Status Start(graph::NodeContext&) override
  {
    return graph::Status::Ok();
  }

  graph::Status HandleData(graph::PortId,
                           const graph::BufferPtr& buffer,
                           graph::NodeContext&,
                           graph::OutputEmitter&) override
  {
    const auto* text = std::any_cast<std::string>(&buffer->payload);
    if (!text || *text != "out:payload")
      return graph::Status::Error(graph::StatusCode::kInvalidArgument,
                                  "unexpected transformed payload");
    ++*data_count_;
    return graph::Status::Ok();
  }

  graph::Status HandleEvent(graph::PortId,
                            const graph::Event& event,
                            graph::NodeContext&,
                            graph::OutputEmitter&) override
  {
    if (event.type == graph::EventType::kEos) ++*eos_count_;
    return graph::Status::Ok();
  }

  graph::Status Pause(graph::PauseMode, graph::NodeContext&) override
  {
    return graph::Status::Ok();
  }

  graph::Status Resume(graph::NodeContext&) override
  {
    return graph::Status::Ok();
  }

  graph::Status Stop(graph::StopReason, graph::NodeContext&) override
  {
    return graph::Status::Ok();
  }

private:
  std::atomic<int>* data_count_;
  std::atomic<int>* eos_count_;
};

void WorkflowContracts()
{
  using namespace graph;
  using namespace std::chrono_literals;
  NodeRegistry     registry;
  std::atomic<int> transformed_data{0}, transformed_eos{0};
  std::atomic<int> sink_data{0}, sink_eos{0};
  std::atomic<int> sink2_data{0}, sink2_eos{0};
  NodeDescriptor   transform_descriptor;
  transform_descriptor.type_name       = "test.transform";
  transform_descriptor.supported_modes = {ExecutionMode::kStreaming};
  transform_descriptor.supported_pause_modes = {PauseMode::kQuiesce};
  transform_descriptor.inputs.push_back({"in", true, Caps{{"text/plain"}}});
  transform_descriptor.outputs.push_back({"out", Caps{{"text/plain"}}});
  GRAPH_EXPECT_STATUS_OK(registry.Register(transform_descriptor, [&] {
    return std::make_unique<TransformNode>(&transformed_data, &transformed_eos);
  }));
  NodeDescriptor sink_descriptor;
  sink_descriptor.type_name       = "test.sink";
  sink_descriptor.supported_modes = {ExecutionMode::kStreaming};
  sink_descriptor.supported_pause_modes = {PauseMode::kQuiesce};
  sink_descriptor.inputs.push_back({"in", true, Caps{{"text/plain"}}});
  GRAPH_EXPECT_STATUS_OK(registry.Register(sink_descriptor, [&] {
    return std::make_unique<SinkNode>(&sink_data, &sink_eos);
  }));
  NodeDescriptor sink2_descriptor = sink_descriptor;
  sink2_descriptor.type_name = "test.sink2";
  GRAPH_EXPECT_STATUS_OK(registry.Register(sink2_descriptor, [&] {
    return std::make_unique<SinkNode>(&sink2_data, &sink2_eos);
  }));

  MessageBus       bus;
  std::atomic<int> state_messages{0};
  auto subscription = bus.Subscribe("workflow/state",
                                    SubscriptionOptions{},
                                    [&](const Message&) { ++state_messages; });
  GRAPH_EXPECT_TRUE(subscription.ok());
  GraphSpec spec;
  spec.schema_version = 1;
  spec.workflow_id    = "integration";
  NodeSpec transform;
  transform.node_id        = "transform";
  transform.type_name      = "test.transform";
  transform.execution_mode = ExecutionMode::kStreaming;
  transform.parameters.emplace("prefix", "out:");
  NodeSpec sink;
  sink.node_id        = "sink";
  sink.type_name      = "test.sink";
  sink.execution_mode = ExecutionMode::kStreaming;
  sink.dependencies.push_back({"transform", DependencyCondition::kStarted});
  NodeSpec sink2 = sink;
  sink2.node_id = "sink2";
  sink2.type_name = "test.sink2";
  spec.nodes = {transform, sink, sink2};
  EdgeSpec edge;
  edge.source         = {"transform", "out"};
  edge.target         = {"sink", "in"};
  edge.caps.types     = {"text/plain"};
  edge.queue.capacity = 2;
  spec.edges.push_back(edge);
  EdgeSpec edge2 = edge;
  edge2.target.node_id = "sink2";
  spec.edges.push_back(edge2);
  spec.completion.conditions.push_back(
    {CompletionKind::kTaskVerified, {}, {"sink", "sink2"}, ""});
  GraphController controller(registry, bus);
  GraphSpec       invalid_completion = spec;
  invalid_completion.workflow_id = "invalid-completion";
  invalid_completion.completion.conditions = {
    {CompletionKind::kAllRequiredEndOfStream,
     {"transform.missing"},
     {},
     ""}};
  auto invalid_workflow = controller.Create(std::move(invalid_completion));
  GRAPH_EXPECT_FALSE(invalid_workflow.ok());
  GRAPH_EXPECT_CODE(invalid_workflow.status(), StatusCode::kNotFound);

  auto            workflow = controller.Create(std::move(spec));
  GRAPH_EXPECT_TRUE(workflow.ok());
  auto instance = std::move(workflow).value();
  GRAPH_EXPECT_STATUS_OK(instance->Start());
  GRAPH_EXPECT_CODE(instance->Pause(PauseMode::kDrain),
                    StatusCode::kFailedPrecondition);
  GRAPH_EXPECT_EQ(instance->state(), WorkflowState::kRunning);
  GRAPH_EXPECT_STATUS_OK(instance->Pause(PauseMode::kQuiesce));
  GRAPH_EXPECT_STATUS_OK(instance->Resume());
  Buffer buffer;
  buffer.type_id = "text/plain";
  buffer.payload = std::string("payload");
  auto pushed    = instance->PushBuffer("transform",
                                        "in",
                                        MakeBuffer(std::move(buffer)),
                                        std::chrono::steady_clock::now() + 1s);
  GRAPH_EXPECT_EQ(pushed.disposition, PushDisposition::kAccepted);
  Event eos;
  eos.type = EventType::kEos;
  pushed   = instance->SendEvent(
    "transform", "in", eos, std::chrono::steady_clock::now() + 1s);
  GRAPH_EXPECT_EQ(pushed.disposition, PushDisposition::kAccepted);
  GRAPH_EXPECT_STATUS_OK(instance->Wait(std::chrono::steady_clock::now() + 2s));
  GRAPH_EXPECT_STATUS_OK(instance->Stop(StopReason::kCompleted));
  GRAPH_EXPECT_STATUS_OK(bus.Drain(std::chrono::steady_clock::now() + 1s));
  GRAPH_EXPECT_EQ(transformed_data.load(), 1);
  GRAPH_EXPECT_EQ(transformed_eos.load(), 1);
  GRAPH_EXPECT_EQ(sink_data.load(), 1);
  GRAPH_EXPECT_EQ(sink_eos.load(), 1);
  GRAPH_EXPECT_EQ(sink2_data.load(), 1);
  GRAPH_EXPECT_EQ(sink2_eos.load(), 1);
  GRAPH_EXPECT_TRUE(state_messages.load() >= 4);

  GraphSpec explicit_spec;
  explicit_spec.schema_version = 1;
  explicit_spec.workflow_id    = "explicit-completion";
  NodeSpec explicit_node;
  explicit_node.node_id        = "sink";
  explicit_node.type_name      = "test.sink";
  explicit_node.execution_mode = ExecutionMode::kStreaming;
  explicit_spec.nodes.push_back(explicit_node);
  explicit_spec.completion.conditions.push_back(
    {CompletionKind::kExplicit, {}, {}, "done"});
  auto explicit_workflow = controller.Create(std::move(explicit_spec));
  GRAPH_EXPECT_TRUE(explicit_workflow.ok());
  auto explicit_instance = std::move(explicit_workflow).value();
  GRAPH_EXPECT_STATUS_OK(explicit_instance->Start());
  GRAPH_EXPECT_STATUS_OK(explicit_instance->Signal("done"));
  GRAPH_EXPECT_STATUS_OK(
    explicit_instance->Wait(std::chrono::steady_clock::now() + 1s));
  GRAPH_EXPECT_STATUS_OK(explicit_instance->Stop(StopReason::kCompleted));
}
}   // namespace

int main()
{
  return graph::test::Run("integration/workflow", &WorkflowContracts);
}
