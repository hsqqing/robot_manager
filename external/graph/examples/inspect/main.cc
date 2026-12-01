// gst-inspect-style introspection for registered node types.
//
// Usage:
//   graph_inspect                       list every registered node type
//   graph_inspect <type>                print one node type in detail
//   graph_inspect <type> <plugin.so>... load plugins before inspecting
//
// Like gst-inspect, the tool is a host process of its own. Plugins are
// discovered from the GRAPH_PLUGIN_PATH environment variable (colon-
// separated directories or files, mirroring GST_PLUGIN_PATH) and from the
// executable's directory (*.so); discovery failures are ignored. Explicitly
// passed .so arguments are loaded too and failures there are fatal. Any
// other argument selects a node type to inspect.
#include "graph/model/graph_spec.h"
#include "graph/plugin/node_registry.h"
#include "graph/plugin/plugin_loader.h"
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace {
using namespace graph;

const char* ExecutionModeName(ExecutionMode mode)
{
  switch (mode) {
  case ExecutionMode::kSingleShot: return "single_shot";
  case ExecutionMode::kPerInput: return "per_input";
  case ExecutionMode::kStreaming: return "streaming";
  case ExecutionMode::kReducer: return "reducer";
  }
  return "unknown";
}

const char* ThreadingModelName(ThreadingModel model)
{
  return model == ThreadingModel::kConcurrent ? "concurrent" : "serial";
}

const char* PauseModeName(PauseMode mode)
{
  switch (mode) {
  case PauseMode::kQuiesce: return "quiesce";
  case PauseMode::kDrain: return "drain";
  case PauseMode::kFreeze: return "freeze";
  case PauseMode::kSafeHold: return "safe_hold";
  }
  return "unknown";
}

const char* DynamicParameterCapabilityName(DynamicParameterCapability capability)
{
  switch (capability) {
  case DynamicParameterCapability::kImmutable: return "immutable";
  case DynamicParameterCapability::kWhilePaused: return "while_paused";
  case DynamicParameterCapability::kBetweenTasks: return "between_tasks";
  }
  return "unknown";
}

std::string OrNone(const std::string& text) { return text.empty() ? "(none)" : text; }

std::string JoinOrNone(const std::vector<std::string>& items)
{
  if (items.empty()) return "(none)";
  std::string text;
  for (std::size_t index = 0; index < items.size(); ++index) {
    if (index != 0) text += ", ";
    text += items[index];
  }
  return text;
}

std::string CapsText(const Caps& caps) { return JoinOrNone(caps.types); }

std::string DefaultValueText(const ParameterValue& value)
{
  switch (value.storage().index()) {
  case 1: return *value.GetIf<bool>() ? "true" : "false";
  case 2: return std::to_string(*value.GetIf<std::int64_t>());
  case 3: return std::to_string(*value.GetIf<double>());
  case 4: return "\"" + *value.GetIf<std::string>() + "\"";
  case 5:
    return std::to_string(value.GetIf<ParameterValue::Bytes>()->size()) +
           " bytes";
  case 6: return "[array]";
  case 7: return "[object]";
  }
  return "(none)";
}

void PrintTypeList(const NodeRegistry& registry)
{
  const auto types = registry.ListTypes();
  if (types.empty()) {
    std::cout << "no node types registered\n"
                 "hint: pass plugin paths as arguments, e.g. graph_inspect "
                 "./libgraph_c_abi_plugin.so\n";
    return;
  }
  std::cout << "Registered node types:\n";
  const auto width = std::max_element(types.begin(), types.end(),
                                      [](const std::string& left,
                                         const std::string& right) {
                                        return left.size() < right.size();
                                      })
                       ->size();
  for (const auto& type : types) {
    const auto descriptor = registry.Describe(type);
    std::cout << "  " << std::left << std::setw(static_cast<int>(width))
              << type;
    if (descriptor.ok() && !descriptor->description.empty())
      std::cout << "  " << descriptor->description;
    std::cout << '\n';
  }
}

void PrintFactoryDetails(const NodeDescriptor& descriptor)
{
  std::cout << "Factory Details:\n";
  std::cout << "  Type name:                     "
            << descriptor.type_name << '\n';
  std::cout << "  Description:                   "
            << OrNone(descriptor.description) << '\n';
  std::cout << "  Threading model:               "
            << ThreadingModelName(descriptor.threading_model) << '\n';
  std::cout << "  Max concurrency:               "
            << descriptor.max_concurrency << '\n';
  std::cout << "  Required capabilities:         "
            << JoinOrNone(descriptor.required_capabilities) << '\n';

  std::cout << "\nExecution modes:                 " << JoinOrNone([&] {
    std::vector<std::string> modes;
    for (const auto mode : descriptor.supported_modes)
      modes.push_back(ExecutionModeName(mode));
    return modes;
  }()) << '\n';

  std::cout << "\nPort templates:\n";
  if (descriptor.inputs.empty() && descriptor.outputs.empty())
    std::cout << "  (none; runtime defaults to one \"in\"/\"out\" port pair)\n";
  for (const auto& input : descriptor.inputs)
    std::cout << "  input  \"" << input.port_id << "\""
              << (input.required ? " (required)" : " (optional)")
              << ", caps: " << CapsText(input.caps) << '\n';
  for (const auto& output : descriptor.outputs)
    std::cout << "  output \"" << output.port_id << "\""
              << ", caps: " << CapsText(output.caps) << '\n';

  std::cout << "\nParameters:\n";
  if (descriptor.parameters.empty()) {
    std::cout << "  (none)\n";
  }
  else {
    std::size_t name_width = 0;
    std::size_t kind_width = 0;
    for (const auto& parameter : descriptor.parameters) {
      name_width = std::max(name_width, parameter.name.size());
      kind_width =
        std::max(kind_width,
                 std::string(ParameterKindName(parameter.kind)).size());
    }
    for (const auto& parameter : descriptor.parameters) {
      std::cout << "  " << std::left
                << std::setw(static_cast<int>(name_width)) << parameter.name
                << "  " << std::setw(static_cast<int>(kind_width))
                << ParameterKindName(parameter.kind) << "  "
                << (parameter.required ? "required" : "optional")
                << "  default " << DefaultValueText(parameter.default_value)
                << '\n';
      if (!parameter.description.empty())
        std::cout << "      " << parameter.description << '\n';
    }
  }

  std::cout << "\nSupported pause modes:           " << JoinOrNone([&] {
    std::vector<std::string> modes;
    for (const auto mode : descriptor.supported_pause_modes)
      modes.push_back(PauseModeName(mode));
    return modes;
  }()) << '\n';
  std::cout << "Dynamic parameter capability:    "
            << DynamicParameterCapabilityName(
                 descriptor.dynamic_parameter_capability)
            << '\n';
}
}   // namespace

int main(int argc, char** argv)
{
  std::vector<std::string> plugins;
  std::vector<std::string> types;
  for (int index = 1; index < argc; ++index) {
    const std::string argument = argv[index];
    if (argument.size() > 3 &&
        argument.rfind(".so") == argument.size() - 3)
      plugins.push_back(argument);
    else
      types.push_back(argument);
  }

  NodeRegistry registry;
  PluginLoader loader(registry);
  std::set<std::string> loaded_paths;
  const auto try_load = [&loader, &loaded_paths](const std::string& path) {
    std::error_code error;
    const auto canonical = std::filesystem::weakly_canonical(path, error);
    const std::string key = error ? path : canonical.string();
    if (loaded_paths.count(key) != 0) return Status::Ok();
    auto status = loader.Load(path);
    if (!status.IsOk()) status = loader.LoadCpp(path);
    if (status.IsOk()) loaded_paths.insert(key);
    return status;
  };
  const auto scan_directory =
    [&try_load](const std::filesystem::path& directory) {
      std::error_code error;
      std::filesystem::directory_iterator iterator(directory, error);
      if (error) return;
      for (; iterator != std::filesystem::directory_iterator();
           iterator.increment(error)) {
        if (error) return;
        if (iterator->path().extension() != ".so") continue;
        try_load(iterator->path().string());
      }
    };

  // Plugin discovery: GRAPH_PLUGIN_PATH (colon-separated dirs or files,
  // mirroring GST_PLUGIN_PATH) plus the executable's own directory.
  if (const char* plugin_path = std::getenv("GRAPH_PLUGIN_PATH")) {
    std::istringstream stream(plugin_path);
    for (std::string item; std::getline(stream, item, ':');) {
      if (item.empty()) continue;
      std::error_code error;
      if (std::filesystem::is_directory(item, error))
        scan_directory(item);
      else if (std::filesystem::exists(item, error))
        try_load(item);
    }
  }
  {
    std::filesystem::path search_directory = argv[0];
    search_directory = search_directory.parent_path();
    if (search_directory.empty()) search_directory = ".";
    scan_directory(search_directory);
  }
  for (const auto& path : plugins) {
    const auto status = try_load(path);
    if (!status.IsOk()) {
      std::cerr << "load plugin failed: " << path << ": "
                << status.Message() << '\n';
      return 1;
    }
  }

  if (types.empty()) {
    PrintTypeList(registry);
    return 0;
  }
  for (const auto& type_name : types) {
    auto descriptor = registry.Describe(type_name);
    if (!descriptor.ok()) {
      std::cerr << descriptor.status().Message() << '\n';
      return 1;
    }
    PrintFactoryDetails(descriptor.value());
  }
  return 0;
}
