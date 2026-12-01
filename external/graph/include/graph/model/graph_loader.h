#ifndef GRAPH_MODEL_GRAPH_LOADER_H_
#define GRAPH_MODEL_GRAPH_LOADER_H_
#include "graph/common/status_or.h"
#include "graph/model/graph_spec.h"
#include <string>

namespace graph {
class GraphLoader
{
public:
  StatusOr<GraphSpec>   Load(GraphSpec spec) const;
  StatusOr<GraphSpec>   LoadJson(const std::string& json_text) const;
  StatusOr<GraphSpec>   LoadJsonFile(const std::string& path) const;
  StatusOr<std::string> Serialize(const GraphSpec& spec,
                                  bool             pretty = true) const;
  Status                SaveFile(const GraphSpec&   spec,
                                 const std::string& path,
                                 bool               pretty = true) const;
};
}   // namespace graph
#endif
