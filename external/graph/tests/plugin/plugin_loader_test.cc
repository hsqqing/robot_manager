#include "graph/plugin/plugin_loader.h"
#include "tests/support/test.h"

namespace {
std::string g_plugin_path;

void PluginLoaderContracts()
{
  const char*         plugin_path = g_plugin_path.c_str();
  graph::NodeRegistry registry;
  graph::PluginLoader loader(registry);
  GRAPH_EXPECT_STATUS_OK(loader.Load(plugin_path));
  GRAPH_EXPECT_TRUE(registry.Has("demo.echo"));
  GRAPH_EXPECT_EQ(loader.LoadedPlugins().size(), std::size_t{1});
  auto descriptor = registry.Describe("demo.echo");
  GRAPH_EXPECT_TRUE(descriptor.ok());
  GRAPH_EXPECT_EQ(descriptor->inputs.size(), std::size_t{1});
  GRAPH_EXPECT_EQ(descriptor->outputs.size(), std::size_t{1});
  GRAPH_EXPECT_EQ(descriptor->description,
                  std::string("Echoes text buffers with a prefix and optional "
                              "uppercasing"));
  GRAPH_EXPECT_EQ(descriptor->parameters.size(), std::size_t{2});
  GRAPH_EXPECT_EQ(descriptor->parameters[0].name, std::string("prefix"));
  GRAPH_EXPECT_EQ(descriptor->parameters[0].kind,
                  graph::ParameterKind::kString);
  GRAPH_EXPECT_EQ(descriptor->parameters[1].name, std::string("uppercase"));
  GRAPH_EXPECT_EQ(descriptor->parameters[1].kind,
                  graph::ParameterKind::kBoolean);
  GRAPH_EXPECT_EQ(graph::ParameterKindOf(descriptor->parameters[1].default_value),
                  graph::ParameterKind::kBoolean);
  auto node = registry.Create("demo.echo");
  GRAPH_EXPECT_TRUE(node.ok());
  graph::ParameterMap parameters;
  parameters.emplace("prefix", "test: ");
  parameters.emplace("uppercase", false);
  GRAPH_EXPECT_STATUS_OK(loader.Unload(plugin_path));
  GRAPH_EXPECT_FALSE(registry.Has("demo.echo"));
  // The node owns a lease on the loaded shared object and remains callable
  // until its instance is destroyed.
  GRAPH_EXPECT_STATUS_OK(node.value()->Configure(parameters));
  node.value().reset();
  GRAPH_EXPECT_CODE(loader.Unload(plugin_path), graph::StatusCode::kNotFound);
}
}   // namespace

int main(int argc, char** argv)
{
  if (argc != 2) {
    std::cerr << "usage: graph_plugin_loader_test <plugin.so>\n";
    return 2;
  }
  g_plugin_path = argv[1];
  return graph::test::Run("plugin/plugin-loader", &PluginLoaderContracts);
}
