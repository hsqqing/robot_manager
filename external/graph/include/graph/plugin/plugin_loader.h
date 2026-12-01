#ifndef GRAPH_PLUGIN_PLUGIN_LOADER_H_
#define GRAPH_PLUGIN_PLUGIN_LOADER_H_
#include "graph/common/status.h"
#include "graph/plugin/abi/plugin_api.h"
#include "graph/plugin/node_registry.h"
#include "graph/plugin/plugin_sdk.h"
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace graph {
class PluginLoader
{
public:
  explicit PluginLoader(NodeRegistry& registry);
  PluginLoader();
  ~PluginLoader();
  Status                   Load(const std::string& path,
                                const std::string& expected_name    = {},
                                const std::string& expected_version = {});
  Status                   LoadCpp(const std::string& path);
  Status                   Unload(const std::string& path);
  std::vector<std::string> LoadedPlugins() const;

private:
  struct LoadedHandle;
  static graph_status_code      RegisterNode(const graph_host_api_v1*,
                                             graph_string_view,
                                             const graph_node_descriptor_v1*,
                                             const graph_node_vtable_v1*,
                                             void*);
  std::unique_ptr<NodeRegistry> owned_registry_;
  NodeRegistry&                 registry_;
  mutable std::mutex            mutex_;
  std::vector<std::string>      plugins_;
  std::vector<std::shared_ptr<LoadedHandle>> handles_;
};
}   // namespace graph
#endif
