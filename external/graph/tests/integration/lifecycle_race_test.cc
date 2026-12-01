#include "graph/plugin/node_registry.h"
#include "graph/runtime/workflow_runtime.h"
#include "tests/support/test.h"
#include <any>
#include <atomic>
#include <chrono>
#include <string>
#include <thread>

namespace {
// Regression guard for the mutex_/lifecycle_mutex_ lock-order inversion:
// node handlers emit while NodeRunner holds lifecycle_mutex_, and lifecycle
// commands take lifecycle_mutex_ after inspecting workflow state under
// mutex_. Racing Pause/Resume/Stop against in-flight emissions must stay
// deadlock-free (ThreadSanitizer verifies the lock order).
class EchoNode final : public graph::Node
{
public:
  explicit EchoNode(std::atomic<int>* handled)
    : handled_(handled)
  {}

  graph::Status Configure(const graph::ParameterMap&) override
  {
    return graph::Status::Ok();
  }

  graph::Status Prepare(graph::NodeContext&) override { return graph::Status::Ok(); }

  graph::Status Start(graph::NodeContext&) override { return graph::Status::Ok(); }

  graph::Status HandleData(graph::PortId,
                           const graph::BufferPtr& buffer,
                           graph::NodeContext&,
                           graph::OutputEmitter& outputs) override
  {
    ++*handled_;
    return outputs.Push(1, buffer);
  }

  graph::Status HandleEvent(graph::PortId,
                            const graph::Event&   event,
                            graph::NodeContext&,
                            graph::OutputEmitter& outputs) override
  {
    return outputs.SendEvent(1, event);
  }

  graph::Status Pause(graph::PauseMode, graph::NodeContext&) override
  {
    return graph::Status::Ok();
  }

  graph::Status Resume(graph::NodeContext&) override { return graph::Status::Ok(); }

  graph::Status Stop(graph::StopReason, graph::NodeContext&) override
  {
    return graph::Status::Ok();
  }

private:
  std::atomic<int>* handled_;
};

class SinkNode final : public graph::Node
{
public:
  explicit SinkNode(std::atomic<int>* handled)
    : handled_(handled)
  {}

  graph::Status Configure(const graph::ParameterMap&) override
  {
    return graph::Status::Ok();
  }

  graph::Status Prepare(graph::NodeContext&) override { return graph::Status::Ok(); }

  graph::Status Start(graph::NodeContext&) override { return graph::Status::Ok(); }

  graph::Status HandleData(graph::PortId,
                           const graph::BufferPtr&,
                           graph::NodeContext&,
                           graph::OutputEmitter&) override
  {
    ++*handled_;
    return graph::Status::Ok();
  }

  graph::Status HandleEvent(graph::PortId,
                            const graph::Event&,
                            graph::NodeContext&,
                            graph::OutputEmitter&) override
  {
    return graph::Status::Ok();
  }

  graph::Status Pause(graph::PauseMode, graph::NodeContext&) override
  {
    return graph::Status::Ok();
  }

  graph::Status Resume(graph::NodeContext&) override { return graph::Status::Ok(); }

  graph::Status Stop(graph::StopReason, graph::NodeContext&) override
  {
    return graph::Status::Ok();
  }

private:
  std::atomic<int>* handled_;
};

void LifecycleRacesWithEmission()
{
  using namespace graph;
  using namespace std::chrono_literals;
  NodeRegistry     registry;
  std::atomic<int> forwarded{0}, sinked{0};
  NodeDescriptor   echo_descriptor;
  echo_descriptor.type_name           = "race.echo";
  echo_descriptor.supported_modes     = {ExecutionMode::kStreaming};
  echo_descriptor.supported_pause_modes = {PauseMode::kQuiesce};
  echo_descriptor.inputs.push_back({"in", true, Caps{}});
  echo_descriptor.outputs.push_back({"out", Caps{}});
  GRAPH_EXPECT_STATUS_OK(registry.Register(echo_descriptor, [&] {
    return std::make_unique<EchoNode>(&forwarded);
  }));
  NodeDescriptor sink_descriptor;
  sink_descriptor.type_name           = "race.sink";
  sink_descriptor.supported_modes     = {ExecutionMode::kStreaming};
  sink_descriptor.supported_pause_modes = {PauseMode::kQuiesce};
  sink_descriptor.inputs.push_back({"in", true, Caps{}});
  GRAPH_EXPECT_STATUS_OK(registry.Register(sink_descriptor, [&] {
    return std::make_unique<SinkNode>(&sinked);
  }));

  MessageBus bus;
  GraphSpec  spec;
  spec.schema_version = 1;
  spec.workflow_id    = "race";
  NodeSpec echo;
  echo.node_id        = "echo";
  echo.type_name      = "race.echo";
  echo.execution_mode = ExecutionMode::kStreaming;
  NodeSpec sink;
  sink.node_id        = "sink";
  sink.type_name      = "race.sink";
  sink.execution_mode = ExecutionMode::kStreaming;
  sink.dependencies.push_back({"echo", DependencyCondition::kStarted});
  spec.nodes = {echo, sink};
  EdgeSpec edge;
  edge.source             = {"echo", "out"};
  edge.target             = {"sink", "in"};
  edge.queue.capacity     = 4;
  edge.queue.backpressure = Backpressure::kBlock;
  spec.edges.push_back(edge);
  spec.completion.conditions.push_back(
    {CompletionKind::kTaskVerified, {}, {"sink"}, ""});

  GraphController controller(registry, bus);
  auto            workflow = controller.Create(std::move(spec));
  GRAPH_EXPECT_TRUE(workflow.ok());
  auto instance = std::move(workflow).value();
  GRAPH_EXPECT_STATUS_OK(instance->Start());

  constexpr int kPayloadCount = 200;
  std::thread   producer([&] {
    for (int index = 0; index < kPayloadCount; ++index) {
      Buffer buffer;
      buffer.type_id = "text/plain";
      buffer.payload = std::string("payload");
      instance->PushBuffer("echo",
                           "in",
                           MakeBuffer(std::move(buffer)),
                           std::chrono::steady_clock::now() + 5s);
    }
    Event eos;
    eos.type = EventType::kEos;
    instance->SendEvent("echo", "in", eos,
                        std::chrono::steady_clock::now() + 5s);
  });

  // Lifecycle commands race against handler emissions; individual commands
  // may legitimately fail once the workflow completes, so only absence of
  // deadlock and full data delivery are asserted.
  for (int round = 0; round != 8; ++round) {
    (void)instance->Pause(PauseMode::kQuiesce);
    std::this_thread::sleep_for(2ms);
    (void)instance->Resume();
    std::this_thread::sleep_for(2ms);
  }
  producer.join();
  GRAPH_EXPECT_STATUS_OK(instance->Wait(std::chrono::steady_clock::now() + 10s));
  GRAPH_EXPECT_STATUS_OK(instance->Stop(StopReason::kCompleted));
  GRAPH_EXPECT_EQ(sinked.load(), kPayloadCount);
}
}   // namespace

int main()
{
  return graph::test::Run("integration/lifecycle_race", &LifecycleRacesWithEmission);
}
