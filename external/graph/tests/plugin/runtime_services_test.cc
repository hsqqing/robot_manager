#include "graph/plugin/plugin_loader.h"
#include "graph/runtime/workflow_runtime.h"
#include "tests/support/runtime_service.h"
#include "tests/support/test.h"

#include <atomic>

namespace {
class Values final : public graph::RuntimeServices
{
public:
  explicit Values(std::int64_t value)
    : value_{sizeof(value_), 1, value}
  {}

  const void* Resolve(std::string_view name,
                      std::uint32_t    version) const noexcept override
  {
    return name == GRAPH_TEST_VALUE_SERVICE && version == 1 ? &value_ : nullptr;
  }

private:
  graph_test_value_v1 value_;
};

class VerifySink final : public graph::Node
{
public:
  explicit VerifySink(std::atomic<int>& received)
    : received_(received)
  {}

  graph::Status Configure(const graph::ParameterMap& p) override
  {
    expected_ = *p.at("expected").GetIf<std::int64_t>();
    return graph::Status::Ok();
  }

  graph::Status HandleData(graph::PortId,
                           const graph::BufferPtr& buffer,
                           graph::NodeContext&,
                           graph::OutputEmitter&) override
  {
    const auto* p     = std::any_cast<graph::ParameterValue>(&buffer->payload);
    const auto* value = p ? p->GetIf<std::int64_t>() : nullptr;
    if (!value || *value != expected_) {
      return graph::Status::Error(graph::StatusCode::kFailedPrecondition,
                                  "runtime services leaked across workflows");
    }
    ++received_;
    return graph::Status::Ok();
  }

private:
  std::int64_t      expected_ = 0;
  std::atomic<int>& received_;
};

graph::GraphSpec Spec(std::int64_t expected)
{
  graph::GraphSpec spec;
  spec.schema_version = 1;
  spec.workflow_id    = "runtime-" + std::to_string(expected);
  graph::NodeSpec source;
  source.node_id        = "source";
  source.type_name      = "test.runtime_source";
  source.execution_mode = graph::ExecutionMode::kStreaming;
  graph::NodeSpec sink;
  sink.node_id                = "sink";
  sink.type_name              = "test.verify";
  sink.execution_mode         = graph::ExecutionMode::kStreaming;
  sink.parameters["expected"] = expected;
  spec.nodes                  = {source, sink};
  graph::EdgeSpec edge;
  edge.source = {"source", "out"};
  edge.target = {"sink", "in"};
  spec.edges.push_back(edge);
  graph::CompletionCondition completed;
  completed.kind     = graph::CompletionKind::kTaskVerified;
  completed.task_ids = {"sink"};
  spec.completion.conditions.push_back(completed);
  return spec;
}

std::string plugin_path;

void RuntimeServices()
{
  using namespace graph;
  std::atomic<int> received{0};
  NodeRegistry     registry;
  PluginLoader     loader(registry);
  GRAPH_EXPECT_STATUS_OK(loader.Load(plugin_path));
  NodeDescriptor sink;
  sink.type_name       = "test.verify";
  sink.supported_modes = {ExecutionMode::kStreaming};
  sink.inputs.push_back({"in", true, {}});
  GRAPH_EXPECT_STATUS_OK(registry.Register(
    sink, [&] { return std::make_unique<VerifySink>(received); }));
  MessageBus                                  bus;
  std::shared_ptr<WorkflowInstance>           first, second;
  std::weak_ptr<const graph::RuntimeServices> first_owner;
  {
    auto values = std::make_shared<Values>(11);
    first_owner = values;
    GraphController controller(registry, bus, values);
    auto            created = controller.Create(Spec(11));
    GRAPH_EXPECT_TRUE(created.ok());
    first = std::move(created).value();
  }
  {
    GraphController controller(registry, bus, std::make_shared<Values>(22));
    auto            created = controller.Create(Spec(22));
    GRAPH_EXPECT_TRUE(created.ok());
    second = std::move(created).value();
  }
  GRAPH_EXPECT_FALSE(first_owner.expired());
  GRAPH_EXPECT_STATUS_OK(first->Start());
  GRAPH_EXPECT_STATUS_OK(second->Start());
  GRAPH_EXPECT_STATUS_OK(
    first->Wait(std::chrono::steady_clock::now() + std::chrono::seconds(2)));
  GRAPH_EXPECT_STATUS_OK(
    second->Wait(std::chrono::steady_clock::now() + std::chrono::seconds(2)));
  GRAPH_EXPECT_STATUS_OK(first->Stop(StopReason::kCompleted));
  GRAPH_EXPECT_STATUS_OK(second->Stop(StopReason::kCompleted));
  GRAPH_EXPECT_EQ(received.load(), 2);
  first.reset();
  GRAPH_EXPECT_TRUE(first_owner.expired());

  GraphController no_services(registry, bus);
  auto            missing = no_services.Create(Spec(33));
  GRAPH_EXPECT_TRUE(missing.ok());
  GRAPH_EXPECT_CODE(missing.value()->Start(), StatusCode::kFailedPrecondition);
  missing.value()->Stop();
}
}   // namespace

int main(int argc, char** argv)
{
  if (argc != 2) return 2;
  plugin_path = argv[1];
  return graph::test::Run("plugin/runtime-services", &RuntimeServices);
}
