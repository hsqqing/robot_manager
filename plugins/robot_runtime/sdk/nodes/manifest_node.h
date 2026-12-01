#pragma once
#include "graph/runtime/node_runner.h"

#include <cmath>
#include <nlohmann/json.hpp>

namespace hf_nodes {
using Json = nlohmann::json;
inline Json ParameterJson(const graph::ParameterValue& value)
{
  return std::visit(
    [](const auto& v) -> Json {
      using T = std::decay_t<decltype(v)>;
      if constexpr (std::is_same_v<T, graph::ParameterArray>) {
        auto result = Json::array();
        for (const auto& item : v)
          result.push_back(ParameterJson(item));
        return result;
      }
      else if constexpr (std::is_same_v<T, graph::ParameterMap>) {
        auto result = Json::object();
        for (const auto& item : v)
          result[item.first] = ParameterJson(item.second);
        return result;
      }
      else
        return Json(v);
    },
    value.storage());
}
// Supported JSON Schema vocabulary is deliberately explicit. The exact same
// manifest is installed for tooling and embedded in the plugin for validation.
inline void ValidateParameters(const Json&        schema,
                               const Json&        value,
                               const std::string& path = "params")
{
  if (schema.contains("oneOf")) {
    int matches = 0;
    for (const auto& alternative : schema.at("oneOf")) {
      try {
        ValidateParameters(alternative, value, path);
        ++matches;
      }
      catch (const std::invalid_argument&) {
      }
    }
    if (matches != 1)
      throw std::invalid_argument(path + ": expected exactly one alternative");
  }
  const auto type  = schema.value("type", std::string());
  bool       valid = type.empty() || (type == "object" && value.is_object()) ||
                     (type == "array" && value.is_array()) ||
                     (type == "string" && value.is_string()) ||
                     (type == "boolean" && value.is_boolean()) ||
                     (type == "integer" && value.is_number_integer()) ||
                     (type == "number" && value.is_number());
  if (!valid)
    throw std::invalid_argument(path + ": expected " + type);
  if (schema.contains("enum") &&
      std::find(schema["enum"].begin(), schema["enum"].end(), value) ==
        schema["enum"].end())
    throw std::invalid_argument(path + ": unsupported value");
  if (value.is_number()) {
    const auto number = value.get<double>();
    if (!std::isfinite(number) ||
        (schema.contains("minimum") &&
         number < schema["minimum"].get<double>()) ||
        (schema.contains("maximum") &&
         number > schema["maximum"].get<double>()))
      throw std::invalid_argument(path + ": out of range");
  }
  if (value.is_string() && value.get_ref<const std::string&>().size() <
                             schema.value("minLength", std::size_t{0}))
    throw std::invalid_argument(path + ": string too short");
  if (value.is_array()) {
    if (value.size() < schema.value("minItems", std::size_t{0}) ||
        value.size() > schema.value("maxItems", value.size()))
      throw std::invalid_argument(path + ": invalid array length");
    if (schema.contains("items"))
      for (std::size_t i = 0; i < value.size(); ++i)
        ValidateParameters(schema["items"], value[i],
                           path + "[" + std::to_string(i) + "]");
  }
  if (value.is_object()) {
    for (const auto& required : schema.value("required", Json::array()))
      if (!value.contains(required.get<std::string>()))
        throw std::invalid_argument(path + ": missing " +
                                    required.get<std::string>());
    const auto properties = schema.value("properties", Json::object());
    for (auto it = value.begin(); it != value.end(); ++it) {
      if (properties.contains(it.key()))
        ValidateParameters(properties[it.key()], it.value(),
                           path + "." + it.key());
      else if (!schema.value("additionalProperties", true))
        throw std::invalid_argument(path + ": unknown " + it.key());
    }
  }
}
template <class Implementation>
class ManifestNode : public graph::Node
{
public:
  ManifestNode(const char* manifest, bool source)
      : manifest_(Json::parse(manifest)), source_(source)
  {}
  graph::Status Configure(const graph::ParameterMap& params) override
  {
    ValidateParameters(manifest_.at("nodes").at(0).at("params_schema"),
                       ParameterJson(params));
    invoked_ = false;
    return implementation_.Configure(params);
  }
  graph::Status Prepare(graph::NodeContext& c) override
  { return implementation_.Prepare(c); }
  graph::Status Start(graph::NodeContext& c) override
  { return implementation_.Start(c); }
  graph::Status Stop(graph::StopReason r, graph::NodeContext& c) override
  { return implementation_.Stop(r, c); }
  graph::Status Pause(graph::PauseMode m, graph::NodeContext& c) override
  { return implementation_.Pause(m, c); }
  graph::Status Resume(graph::NodeContext& c) override
  { return implementation_.Resume(c); }
  graph::Status Produce(graph::NodeContext&   c,
                        graph::OutputEmitter& out) override
  { return implementation_.Produce(c, out); }
  graph::Status HandleEvent(graph::PortId         p,
                            const graph::Event&   e,
                            graph::NodeContext&   c,
                            graph::OutputEmitter& out) override
  { return implementation_.HandleEvent(p, e, c, out); }
  graph::Status HandleData(graph::PortId           p,
                           const graph::BufferPtr& b,
                           graph::NodeContext&     c,
                           graph::OutputEmitter&   out) override
  {
    if (!source_ && invoked_)
      return graph::Status::Error(graph::StatusCode::kFailedPrecondition,
                                  "task received more than one activation");
    invoked_ = true;
    return implementation_.HandleData(p, b, c, out);
  }

private:
  Json           manifest_;
  bool           source_, invoked_ = false;
  Implementation implementation_;
};
}  // namespace hf_nodes
