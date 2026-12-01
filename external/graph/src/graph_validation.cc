#include "graph/plugin/graph_validation.h"

#include <algorithm>
#include <map>
#include <set>

namespace graph {
namespace {
template<class Ports>
Status ValidatePort(const Ports& ports, const std::string& port_id,
                    const Caps& caps, const char* direction)
{
  if (ports.empty()) return Status::Ok();
  const auto port = std::find_if(ports.begin(), ports.end(),
    [&](const auto& candidate) { return candidate.port_id == port_id; });
  if (port == ports.end())
    return Status::Error(StatusCode::kNotFound,
                         std::string(direction) + " port is not declared: " + port_id);
  for (const auto& required : caps.types)
    if (!port->caps.types.empty() &&
        std::find(port->caps.types.begin(), port->caps.types.end(), required) == port->caps.types.end())
      return Status::Error(StatusCode::kFailedPrecondition,
                           std::string(direction) + " port capability mismatch");
  return Status::Ok();
}
}  // namespace

StatusOr<GraphSpec> ValidateRegisteredGraph(GraphSpec spec, const NodeRegistry& registry)
{
  const auto structural = ValidateGraphSpec(spec);
  if (!structural.IsOk()) return structural;
  std::map<std::string, std::size_t> incoming_edges;
  for (const auto& edge : spec.edges) ++incoming_edges[edge.target.node_id];
  std::map<std::string, NodeDescriptor> descriptors;
  for (auto& node : spec.nodes) {
    const auto descriptor = registry.Describe(node.type_name);
    if (!descriptor.ok()) return descriptor.status();
    if (descriptor->max_input_edges && incoming_edges[node.node_id] > descriptor->max_input_edges)
      return Status::Error(StatusCode::kInvalidArgument,
                           "implicit fan-in exceeds node contract: " + node.node_id);
    if (!descriptor->supported_modes.empty() &&
        std::find(descriptor->supported_modes.begin(), descriptor->supported_modes.end(),
                  node.execution_mode) == descriptor->supported_modes.end())
      return Status::Error(StatusCode::kFailedPrecondition,
                           "node type does not support requested execution mode: " + node.type_name);
    std::set<std::string> declared_parameters;
    for (const auto& parameter : descriptor->parameters) {
      declared_parameters.insert(parameter.name);
      const auto value = node.parameters.find(parameter.name);
      if (value == node.parameters.end()) {
        const auto kind = ParameterKindOf(parameter.default_value);
        if (parameter.required && kind == ParameterKind::kNull)
          return Status::Error(StatusCode::kInvalidArgument,
                               "required parameter is missing: " + node.node_id + "." + parameter.name);
        if (kind != ParameterKind::kNull)
          node.parameters.emplace(parameter.name, parameter.default_value);
      }
      else {
        const auto kind = ParameterKindOf(value->second);
        if (kind != parameter.kind &&
            !(parameter.kind == ParameterKind::kNumber && kind == ParameterKind::kInteger))
          return Status::Error(StatusCode::kInvalidArgument,
                               "parameter type mismatch: " + node.node_id + "." + parameter.name);
      }
    }
    // Empty descriptors delegate parameter validation to Configure.
    for (const auto& parameter : node.parameters)
      if (!declared_parameters.empty() && !declared_parameters.count(parameter.first))
        return Status::Error(StatusCode::kInvalidArgument,
                             "unknown parameter: " + node.node_id + "." + parameter.first);
    descriptors.emplace(node.node_id, descriptor.value());
  }
  for (const auto& edge : spec.edges) {
    auto status = ValidatePort(descriptors.at(edge.source.node_id).outputs,
                                edge.source.port_id, edge.caps, "output");
    if (!status.IsOk()) return status;
    status = ValidatePort(descriptors.at(edge.target.node_id).inputs,
                           edge.target.port_id, edge.caps, "input");
    if (!status.IsOk()) return status;
  }
  // Structural validation already checked the node references and syntax.
  for (const auto& condition : spec.completion.conditions) {
    if (condition.kind != CompletionKind::kAllRequiredEndOfStream &&
        condition.kind != CompletionKind::kAnyEndOfStream)
      continue;
    for (const auto& terminal : condition.terminal_ports) {
      const auto separator = terminal.rfind('.');
      const auto& outputs = descriptors.at(terminal.substr(0, separator)).outputs;
      const auto port_id = terminal.substr(separator + 1);
      if (std::none_of(outputs.begin(), outputs.end(),
            [&](const auto& port) { return port.port_id == port_id; }))
        return Status::Error(StatusCode::kNotFound,
                             "completion output port is not declared: " + terminal);
    }
  }
  return spec;
}
}  // namespace graph
