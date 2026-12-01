#include "graph/model/graph_spec.h"
#include <functional>
#include <map>
#include <set>
#include <tuple>

namespace graph {
namespace {
template<typename Enum> bool InRange(Enum value, Enum first, Enum last)
{
  return value >= first && value <= last;
}

bool HasNodePort(const std::string&           value,
                 const std::set<std::string>& node_ids)
{
  const auto separator = value.rfind('.');
  return separator != std::string::npos && separator > 0 &&
         separator + 1 < value.size() &&
         node_ids.count(value.substr(0, separator)) != 0;
}
}   // namespace

Status ValidateGraphSpec(const GraphSpec& graph_spec)
{
  if (graph_spec.schema_version != 1)
    return Status::Error(StatusCode::kInvalidArgument,
                         "only graph schema_version 1 is supported");
  if (graph_spec.workflow_id.empty())
    return Status::Error(StatusCode::kInvalidArgument,
                         "workflow_id is required");
  for (const auto& plugin : graph_spec.plugins)
    if (plugin.empty())
      return Status::Error(StatusCode::kInvalidArgument,
                           "plugin path must not be empty");
  if (graph_spec.nodes.empty())
    return Status::Error(StatusCode::kInvalidArgument,
                         "workflow must contain at least one node");
  if (graph_spec.completion.conditions.empty())
    return Status::Error(StatusCode::kInvalidArgument,
                         "completion conditions must not be empty");
  if (!InRange(graph_spec.completion.op,
               CompletionOperator::kAll,
               CompletionOperator::kAny) ||
      graph_spec.completion.idle_timeout.count() < 0)
    return Status::Error(StatusCode::kInvalidArgument,
                         "invalid completion policy");

  std::set<std::string> node_ids;
  for (const auto& node_spec : graph_spec.nodes) {
    if (node_spec.node_id.empty() || node_spec.type_name.empty())
      return Status::Error(StatusCode::kInvalidArgument,
                           "node id and type are required");
    if (!node_ids.insert(node_spec.node_id).second)
      return Status::Error(StatusCode::kAlreadyExists,
                           "duplicate node id: " + node_spec.node_id);
    if (!InRange(node_spec.execution_mode,
                 ExecutionMode::kSingleShot,
                 ExecutionMode::kReducer))
      return Status::Error(
        StatusCode::kInvalidArgument,
        "node has an invalid enum value: " + node_spec.node_id);
  }

  std::map<std::string, int>                      visit_marks;
  std::map<std::string, std::vector<std::string>> dependencies;
  for (const auto& node_spec : graph_spec.nodes) {
    std::set<std::string> unique_dependencies;
    for (const auto& dependency : node_spec.dependencies) {
      if (!node_ids.count(dependency.node_id))
        return Status::Error(
          StatusCode::kNotFound,
          "dependency node not found: " + dependency.node_id);
      if (dependency.node_id == node_spec.node_id ||
          !unique_dependencies.insert(dependency.node_id).second)
        return Status::Error(
          StatusCode::kInvalidArgument,
          "invalid or duplicate dependency on node: " + dependency.node_id);
      if (!InRange(dependency.condition,
                   DependencyCondition::kStarted,
                   DependencyCondition::kVerified))
        return Status::Error(StatusCode::kInvalidArgument,
                             "invalid dependency condition");
      dependencies[node_spec.node_id].push_back(dependency.node_id);
    }
  }
  std::function<bool(const std::string&)> has_cycle =
    [&](const std::string& node_id) {
      if (visit_marks[node_id] == 1) return true;
      if (visit_marks[node_id] == 2) return false;
      visit_marks[node_id] = 1;
      for (const auto& dependency : dependencies[node_id])
        if (has_cycle(dependency)) return true;
      visit_marks[node_id] = 2;
      return false;
    };
  for (const auto& node_id : node_ids)
    if (has_cycle(node_id))
      return Status::Error(StatusCode::kInvalidArgument,
                           "dependency cycle detected");

  std::set<std::tuple<std::string, std::string, std::string, std::string>>
    edge_keys;
  for (const auto& edge : graph_spec.edges) {
    if (!node_ids.count(edge.source.node_id) ||
        !node_ids.count(edge.target.node_id))
      return Status::Error(StatusCode::kNotFound, "edge node not found");
    if (edge.source.port_id.empty() || edge.target.port_id.empty() ||
        edge.queue.capacity == 0 ||
        !InRange(
          edge.queue.backpressure, Backpressure::kBlock, Backpressure::kFail))
      return Status::Error(StatusCode::kInvalidArgument,
                           "edge has invalid port, capacity, or policy");
    const auto key = std::make_tuple(edge.source.node_id,
                                     edge.source.port_id,
                                     edge.target.node_id,
                                     edge.target.port_id);
    if (!edge_keys.insert(key).second)
      return Status::Error(StatusCode::kAlreadyExists, "duplicate edge");
    for (const auto& type : edge.caps.types)
      if (type.empty())
        return Status::Error(StatusCode::kInvalidArgument,
                             "required capability type must not be empty");
  }
  for (const auto& condition : graph_spec.completion.conditions) {
    if (!InRange(condition.kind,
                 CompletionKind::kAllRequiredEndOfStream,
                 CompletionKind::kExplicit))
      return Status::Error(StatusCode::kInvalidArgument,
                           "invalid completion condition kind");
    if (condition.kind == CompletionKind::kTaskVerified) {
      if (!condition.terminal_ports.empty() || !condition.signal_name.empty())
        return Status::Error(StatusCode::kInvalidArgument,
                             "task_verified condition has unrelated fields");
      if (condition.task_ids.empty())
        return Status::Error(StatusCode::kInvalidArgument,
                             "task_verified requires task_ids");
      for (const auto& task_id : condition.task_ids)
        if (!node_ids.count(task_id))
          return Status::Error(StatusCode::kNotFound,
                               "completion task node not found: " + task_id);
    }
    if (condition.kind == CompletionKind::kAllRequiredEndOfStream ||
        condition.kind == CompletionKind::kAnyEndOfStream) {
      if (!condition.task_ids.empty() || !condition.signal_name.empty())
        return Status::Error(StatusCode::kInvalidArgument,
                             "EOS condition has unrelated fields");
      if (condition.terminal_ports.empty())
        return Status::Error(StatusCode::kInvalidArgument,
                             "EOS condition requires terminal_ports");
      for (const auto& terminal_port : condition.terminal_ports)
        if (!HasNodePort(terminal_port, node_ids))
          return Status::Error(
            StatusCode::kNotFound,
            "completion terminal port is invalid: " + terminal_port);
    }
    if (condition.kind == CompletionKind::kExplicit) {
      if (!condition.terminal_ports.empty() || !condition.task_ids.empty() ||
          condition.signal_name.empty())
        return Status::Error(StatusCode::kInvalidArgument,
                             "explicit condition has invalid fields");
    }
    if (condition.kind == CompletionKind::kOperatorAcknowledged &&
        (!condition.terminal_ports.empty() || !condition.task_ids.empty() ||
         !condition.signal_name.empty()))
      return Status::Error(StatusCode::kInvalidArgument,
                           "operator acknowledgement condition has fields");
    if (condition.kind != CompletionKind::kExplicit &&
        condition.kind != CompletionKind::kOperatorAcknowledged &&
        !condition.signal_name.empty())
      return Status::Error(StatusCode::kInvalidArgument,
                           "signal_name is only valid for explicit conditions");
  }
  return Status::Ok();
}
}   // namespace graph
