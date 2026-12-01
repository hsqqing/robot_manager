#include "graph/model/graph_loader.h"
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>

namespace graph {
namespace {
using Json = nlohmann::json;

void CheckKeys(const Json&                        object,
               std::initializer_list<const char*> allowed,
               const std::string&                 location)
{
  if (!object.is_object())
    throw std::invalid_argument(location + " must be an object");
  std::set<std::string> names;
  for (const auto* name : allowed) names.insert(name);
  for (auto iterator = object.begin(); iterator != object.end(); ++iterator)
    if (!names.count(iterator.key()) && iterator.key().rfind("x-", 0) != 0)
      throw std::invalid_argument("unknown field " + location + "." +
                                  iterator.key());
}

Json ToJson(const ParameterValue& value)
{
  const auto& storage = value.storage();
  if (std::holds_alternative<std::nullptr_t>(storage)) return nullptr;
  if (const auto* item = std::get_if<bool>(&storage)) return *item;
  if (const auto* item = std::get_if<std::int64_t>(&storage)) return *item;
  if (const auto* item = std::get_if<double>(&storage)) return *item;
  if (const auto* item = std::get_if<std::string>(&storage)) return *item;
  if (const auto* item = std::get_if<ParameterValue::Bytes>(&storage))
    return Json{{"$bytes", *item}};
  if (const auto* items = std::get_if<ParameterArray>(&storage)) {
    Json result = Json::array();
    for (const auto& item : *items) result.push_back(ToJson(item));
    return result;
  }
  Json result = Json::object();
  for (const auto& item : std::get<ParameterObject>(storage))
    result[item.first] = ToJson(item.second);
  return result;
}

ParameterValue FromJson(const Json& value)
{
  if (value.is_null()) return nullptr;
  if (value.is_boolean()) return value.get<bool>();
  if (value.is_number_integer()) return value.get<std::int64_t>();
  if (value.is_number_unsigned()) {
    const auto number = value.get<std::uint64_t>();
    if (number > static_cast<std::uint64_t>(INT64_MAX))
      throw std::invalid_argument("parameter integer is out of range");
    return static_cast<std::int64_t>(number);
  }
  if (value.is_number_float()) return value.get<double>();
  if (value.is_string()) return value.get<std::string>();
  if (value.is_array()) {
    ParameterArray result;
    for (const auto& item : value) result.emplace_back(FromJson(item));
    return result;
  }
  if (value.size() == 1 && value.contains("$bytes"))
    return value.at("$bytes").get<ParameterValue::Bytes>();
  ParameterObject result;
  for (auto iterator = value.begin(); iterator != value.end(); ++iterator)
    result.emplace(iterator.key(), FromJson(iterator.value()));
  return result;
}

template<typename Enum>
Enum ParseEnum(const Json&                        value,
               std::initializer_list<const char*> names,
               const std::string&                 field)
{
  if (value.is_string()) {
    std::size_t index = 0;
    for (const auto* name : names) {
      if (value.get<std::string>() == name) return static_cast<Enum>(index);
      ++index;
    }
  }
  else if (value.is_number_integer()) {
    const auto index = value.get<int>();
    if (index >= 0 && static_cast<std::size_t>(index) < names.size())
      return static_cast<Enum>(index);
  }
  throw std::invalid_argument("invalid enum value for " + field);
}

template<typename Enum>
std::string EnumName(Enum value, std::initializer_list<const char*> names)
{
  const auto index = static_cast<std::size_t>(value);
  if (index >= names.size()) throw std::invalid_argument("invalid enum value");
  return *(names.begin() + index);
}

PortRef ParsePort(const Json& value, const std::string& location)
{
  CheckKeys(value, {"node", "port"}, location);
  return {value.at("node").get<std::string>(),
          value.at("port").get<std::string>()};
}

Json PortJson(const PortRef& port)
{
  return {{"node", port.node_id}, {"port", port.port_id}};
}

}   // namespace

StatusOr<GraphSpec> GraphLoader::Load(GraphSpec graph_spec) const
{
  const auto status = ValidateGraphSpec(graph_spec);
  if (!status.IsOk()) return status;
  return graph_spec;
}

StatusOr<GraphSpec> GraphLoader::LoadJson(const std::string& json_text) const
{
  try {
    const auto document = Json::parse(json_text);
    CheckKeys(document,
              {"schema_version",
               "workflow_id",
               "revision",
               "plugins",
               "nodes",
               "edges",
               "completion"},
              "graph");
    GraphSpec spec;
    spec.schema_version = document.at("schema_version").get<std::uint32_t>();
    spec.workflow_id    = document.at("workflow_id").get<std::string>();
    spec.revision       = document.value("revision", std::uint64_t{0});
    spec.plugins        = document.value("plugins", std::vector<std::string>{});

    for (const auto& node_json : document.at("nodes")) {
      CheckKeys(node_json,
                {"id", "type", "execution_mode", "parameters", "depends_on"},
                "node");
      NodeSpec node;
      node.node_id        = node_json.at("id").get<std::string>();
      node.type_name      = node_json.at("type").get<std::string>();
      node.execution_mode = ParseEnum<ExecutionMode>(
        node_json.value("execution_mode", Json("single_shot")),
        {"single_shot", "per_input", "streaming", "reducer"},
        "execution_mode");
      if (node_json.contains("parameters")) {
        const auto  value  = FromJson(node_json.at("parameters"));
        const auto* object = value.GetIf<ParameterObject>();
        if (!object)
          throw std::invalid_argument("node.parameters must be an object");
        node.parameters = *object;
      }
      for (const auto& dependency_json :
           node_json.value("depends_on", Json::array())) {
        if (dependency_json.is_string()) {
          node.dependencies.push_back({dependency_json.get<std::string>(),
                                       DependencyCondition::kCompleted});
        }
        else {
          CheckKeys(dependency_json, {"node", "condition"}, "dependency");
          node.dependencies.push_back(
            {dependency_json.at("node").get<std::string>(),
             ParseEnum<DependencyCondition>(
               dependency_json.value("condition", Json("completed")),
               {"started", "completed", "verified"},
               "dependency.condition")});
        }
      }
      spec.nodes.push_back(std::move(node));
    }

    for (const auto& edge_json : document.value("edges", Json::array())) {
      CheckKeys(edge_json, {"from", "to", "caps", "queue"}, "edge");
      EdgeSpec edge;
      edge.source     = ParsePort(edge_json.at("from"), "data_edge.from");
      edge.target     = ParsePort(edge_json.at("to"), "data_edge.to");
      edge.caps.types = edge_json.value("caps", std::vector<std::string>{});
      const auto queue_json = edge_json.value("queue", Json::object());
      CheckKeys(queue_json, {"capacity", "backpressure"}, "edge.queue");
      edge.queue.backpressure = ParseEnum<Backpressure>(
        queue_json.value("backpressure", Json("block")),
        {"block", "drop_newest", "drop_oldest", "latest", "fail"},
        "edge.queue.backpressure");
      edge.queue.capacity = queue_json.value("capacity", std::size_t{1024});
      spec.edges.push_back(std::move(edge));
    }

    const auto& completion = document.at("completion");
    CheckKeys(completion,
              {"op", "idle_timeout_ms", "conditions", "signal"},
              "completion");
    spec.completion.op = ParseEnum<CompletionOperator>(
      completion.value("op", Json("all")), {"all", "any"}, "completion.op");
    spec.completion.idle_timeout = std::chrono::milliseconds(
      completion.value("idle_timeout_ms", std::int64_t{0}));
    if (completion.contains("signal")) {
      spec.completion.conditions.push_back(
        {CompletionKind::kExplicit,
         {},
         {},
         completion.at("signal").get<std::string>()});
    }
    for (const auto& condition_json :
         completion.value("conditions", Json::array())) {
      CheckKeys(condition_json,
                {"kind", "terminal_ports", "task_ids", "signal_name"},
                "completion.condition");
      CompletionCondition condition;
      condition.kind = ParseEnum<CompletionKind>(condition_json.at("kind"),
                                                 {"all_required_eos",
                                                  "any_eos",
                                                  "task_verified",
                                                  "operator_acknowledged",
                                                  "explicit"},
                                                 "completion.condition.kind");
      condition.terminal_ports =
        condition_json.value("terminal_ports", std::vector<std::string>{});
      condition.task_ids =
        condition_json.value("task_ids", std::vector<std::string>{});
      condition.signal_name = condition_json.value("signal_name", "");
      spec.completion.conditions.push_back(std::move(condition));
    }
    return Load(std::move(spec));
  }
  catch (const std::exception& exception) {
    return Status::Error(
      StatusCode::kInvalidArgument,
      std::string("invalid graph JSON: ") + exception.what());
  }
}

StatusOr<GraphSpec> GraphLoader::LoadJsonFile(const std::string& path) const
{
  std::ifstream input(path);
  if (!input)
    return Status::Error(StatusCode::kNotFound,
                         "cannot open graph JSON: " + path);
  return LoadJson(std::string(std::istreambuf_iterator<char>(input), {}));
}

StatusOr<std::string> GraphLoader::Serialize(const GraphSpec& spec,
                                             bool             pretty) const
{
  const auto status = ValidateGraphSpec(spec);
  if (!status.IsOk()) return status;
  try {
    Json document     = {{"schema_version", spec.schema_version},
                         {"workflow_id", spec.workflow_id},
                         {"revision", spec.revision},
                         {"plugins", spec.plugins}};
    document["nodes"] = Json::array();
    for (const auto& node : spec.nodes) {
      Json value = {
        {"id", node.node_id},
        {"type", node.type_name},
        {"execution_mode",
         EnumName(node.execution_mode,
                  {"single_shot", "per_input", "streaming", "reducer"})}};
      value["parameters"] = Json::object();
      for (const auto& parameter : node.parameters)
        value["parameters"][parameter.first] = ToJson(parameter.second);
      value["depends_on"] = Json::array();
      for (const auto& dependency : node.dependencies)
        value["depends_on"].push_back(
          {{"node", dependency.node_id},
           {"condition",
            EnumName(dependency.condition,
                     {"started", "completed", "verified"})}});
      document["nodes"].push_back(std::move(value));
    }
    document["edges"] = Json::array();
    for (const auto& edge : spec.edges)
      document["edges"].push_back(
        {{"from", PortJson(edge.source)},
         {"to", PortJson(edge.target)},
         {"caps", edge.caps.types},
         {"queue",
          {{"backpressure",
            EnumName(
              edge.queue.backpressure,
              {"block", "drop_newest", "drop_oldest", "latest", "fail"})},
           {"capacity", edge.queue.capacity}}}});
    document["completion"] = {
      {"op", EnumName(spec.completion.op, {"all", "any"})},
      {"idle_timeout_ms", spec.completion.idle_timeout.count()},
      {"conditions", Json::array()}};
    for (const auto& condition : spec.completion.conditions)
      document["completion"]["conditions"].push_back(
        {{"kind",
          EnumName(condition.kind,
                   {"all_required_eos",
                    "any_eos",
                    "task_verified",
                    "operator_acknowledged",
                    "explicit"})},
         {"terminal_ports", condition.terminal_ports},
         {"task_ids", condition.task_ids},
         {"signal_name", condition.signal_name}});
    return document.dump(pretty ? 2 : -1);
  }
  catch (const std::exception& exception) {
    return Status::Error(
      StatusCode::kInvalidArgument,
      std::string("cannot serialize graph: ") + exception.what());
  }
}

Status GraphLoader::SaveFile(const GraphSpec&   spec,
                             const std::string& path,
                             bool               pretty) const
{
  const auto serialized = Serialize(spec, pretty);
  if (!serialized.ok()) return serialized.status();
  std::ofstream output(path);
  if (!output)
    return Status::Error(StatusCode::kUnavailable,
                         "cannot write graph JSON: " + path);
  output << serialized.value();
  return output
           ? Status::Ok()
           : Status::Error(StatusCode::kUnavailable, "write graph JSON failed");
}
}   // namespace graph
