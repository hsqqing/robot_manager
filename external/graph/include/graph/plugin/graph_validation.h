#pragma once

#include "graph/model/graph_spec.h"
#include "graph/plugin/node_registry.h"

namespace graph {
// Pure registry-aware validation. Applies descriptor defaults without creating
// nodes, invoking callbacks, opening resources, or starting scheduler threads.
StatusOr<GraphSpec> ValidateRegisteredGraph(GraphSpec           spec,
                                            const NodeRegistry& registry);
}   // namespace graph
