#include "graph/model/graph_loader.h"
#include "tests/support/test.h"
#include <chrono>
#include <fstream>

namespace {
graph::GraphSpec ValidGraph()
{
  graph::GraphSpec spec;
  spec.schema_version = 1;
  spec.workflow_id    = "loader-test";
  graph::NodeSpec source;
  source.node_id        = "source";
  source.type_name      = "demo.source";
  source.execution_mode = graph::ExecutionMode::kStreaming;
  source.parameters.emplace("limit", 4);
  graph::NodeSpec sink;
  sink.node_id        = "sink";
  sink.type_name      = "demo.sink";
  sink.execution_mode = graph::ExecutionMode::kStreaming;
  sink.dependencies.push_back({"source", graph::DependencyCondition::kStarted});
  spec.nodes = {source, sink};
  graph::EdgeSpec edge;
  edge.source             = {"source", "out"};
  edge.target             = {"sink", "in"};
  edge.caps.types         = {"text/plain"};
  edge.queue.capacity     = 8;
  edge.queue.backpressure = graph::Backpressure::kDropOldest;
  spec.edges.push_back(edge);
  spec.completion.conditions.push_back(
    {graph::CompletionKind::kTaskVerified, {}, {"sink"}, ""});
  return spec;
}

void GraphLoaderContracts()
{
  graph::GraphLoader loader;
  const auto         spec = ValidGraph();
  GRAPH_EXPECT_STATUS_OK(loader.Load(spec).status());
  const auto json = loader.Serialize(spec, false);
  GRAPH_EXPECT_TRUE(json.ok());
  GRAPH_EXPECT_TRUE(json.value().find("\"edges\"") != std::string::npos);
  const auto round_trip = loader.LoadJson(json.value());
  GRAPH_EXPECT_TRUE(round_trip.ok());
  GRAPH_EXPECT_EQ(round_trip->workflow_id, std::string("loader-test"));
  GRAPH_EXPECT_EQ(round_trip->edges.size(), std::size_t{1});
  GRAPH_EXPECT_EQ(round_trip->edges[0].queue.capacity, std::size_t{8});

  const auto invalid_schema = loader.LoadJson("{\"schema_version\":2}");
  GRAPH_EXPECT_CODE(invalid_schema.status(),
                    graph::StatusCode::kInvalidArgument);
  auto duplicate = spec;
  duplicate.edges.push_back(duplicate.edges.front());
  GRAPH_EXPECT_CODE(loader.Load(duplicate).status(),
                    graph::StatusCode::kAlreadyExists);
  auto cyclic = spec;
  cyclic.nodes[0].dependencies.push_back(
    {"sink", graph::DependencyCondition::kCompleted});
  GRAPH_EXPECT_CODE(loader.Load(cyclic).status(),
                    graph::StatusCode::kInvalidArgument);

  const std::string path = "/tmp/graph_loader_test.json";
  GRAPH_EXPECT_STATUS_OK(loader.SaveFile(spec, path, true));
  GRAPH_EXPECT_TRUE(loader.LoadJsonFile(path).ok());
}
}   // namespace

int main()
{
  return graph::test::Run("model/graph-loader", &GraphLoaderContracts);
}
