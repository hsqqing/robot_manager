#include "graph/plugin/node_registry.h"
#include "tests/support/test.h"

namespace {
class MinimalNode final : public graph::Node
{
public:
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
                           const graph::BufferPtr&,
                           graph::NodeContext&,
                           graph::OutputEmitter&) override
  {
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

  graph::Status Resume(graph::NodeContext&) override
  {
    return graph::Status::Ok();
  }

  graph::Status Stop(graph::StopReason, graph::NodeContext&) override
  {
    return graph::Status::Ok();
  }
};

void RegistryContracts()
{
  graph::NodeRegistry   registry;
  graph::NodeDescriptor descriptor;
  descriptor.type_name       = "test.minimal";
  descriptor.description     = "minimal node for registry tests";
  descriptor.supported_modes = {graph::ExecutionMode::kStreaming};
  descriptor.inputs.push_back({"in", true, graph::Caps{{"text/plain"}}});
  descriptor.outputs.push_back({"out", graph::Caps{{"text/plain"}}});
  descriptor.parameters.push_back({"prefix", graph::ParameterKind::kString,
                                   false, std::string(""),
                                   "text prepended to the payload"});
  GRAPH_EXPECT_STATUS_OK(registry.Register(
    descriptor, [] { return std::make_unique<MinimalNode>(); }));
  GRAPH_EXPECT_TRUE(registry.Has("test.minimal"));
  GRAPH_EXPECT_EQ(registry.ListTypes().size(), std::size_t{1});
  auto description = registry.Describe("test.minimal");
  GRAPH_EXPECT_TRUE(description.ok());
  GRAPH_EXPECT_EQ(description->inputs[0].port_id, std::string("in"));
  GRAPH_EXPECT_EQ(description->description,
                  std::string("minimal node for registry tests"));
  GRAPH_EXPECT_EQ(description->parameters.size(), std::size_t{1});
  GRAPH_EXPECT_EQ(description->parameters[0].name, std::string("prefix"));
  GRAPH_EXPECT_EQ(description->parameters[0].kind,
                  graph::ParameterKind::kString);
  GRAPH_EXPECT_EQ(graph::ParameterKindOf(description->parameters[0].default_value),
                  graph::ParameterKind::kString);
  auto node = registry.Create("test.minimal");
  GRAPH_EXPECT_TRUE(node.ok());
  GRAPH_EXPECT_TRUE(node.value() != nullptr);
  auto missing = registry.Create("test.missing");
  GRAPH_EXPECT_CODE(missing.status(), graph::StatusCode::kNotFound);
  GRAPH_EXPECT_CODE(
    registry.Register("test.minimal",
                      [] { return std::make_unique<MinimalNode>(); }),
                    graph::StatusCode::kAlreadyExists);
  auto invalid = descriptor;
  invalid.parameters.push_back(invalid.parameters.front());
  GRAPH_EXPECT_CODE(
    registry.Register(invalid, [] { return std::make_unique<MinimalNode>(); }),
    graph::StatusCode::kAlreadyExists);
  GRAPH_EXPECT_STATUS_OK(registry.Unregister("test.minimal"));
  GRAPH_EXPECT_FALSE(registry.Has("test.minimal"));
}
}   // namespace

int main()
{
  return graph::test::Run("plugin/node-registry", &RegistryContracts);
}
