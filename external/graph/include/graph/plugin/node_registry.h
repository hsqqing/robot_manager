#ifndef GRAPH_PLUGIN_NODE_REGISTRY_H_
#define GRAPH_PLUGIN_NODE_REGISTRY_H_

#include "graph/common/status_or.h"
#include "graph/model/graph_spec.h"
#include "graph/runtime/node_runner.h"
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace graph {
class PluginLoader;

class NodeRegistry
{
public:
  using Factory = std::function<std::unique_ptr<Node>()>;
  Status Register(std::string type_name, Factory factory);
  Status Register(NodeDescriptor descriptor, Factory factory);
  Status Unregister(const std::string& type_name);
  bool   Has(const std::string& type_name) const;
  StatusOr<std::unique_ptr<Node>> Create(const std::string& type_name) const;
  StatusOr<NodeDescriptor>        Describe(const std::string& type_name) const;
  std::vector<std::string>        ListTypes() const;

private:
  friend class PluginLoader;

  struct Entry
  {
    Factory               factory;
    NodeDescriptor        descriptor;
    std::shared_ptr<void> owner;
  };

  void                     BeginOwnedRegistration(std::shared_ptr<void> owner);
  void                     EndOwnedRegistration();
  std::vector<std::string> TypesOwnedBy(
    const std::shared_ptr<void>& owner) const;
  Status                       UnregisterOwned(const std::string&           type_name,
                                               const std::shared_ptr<void>& owner);
  mutable std::mutex           mutex_;
  std::map<std::string, Entry> entries_;
  std::map<std::thread::id, std::shared_ptr<void>> registration_owners_;
};
}   // namespace graph
#endif
