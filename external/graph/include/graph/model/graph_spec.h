#ifndef GRAPH_MODEL_GRAPH_SPEC_H_
#define GRAPH_MODEL_GRAPH_SPEC_H_
#include "graph/common/status.h"
#include "graph/model/edge.h"
#include "graph/model/parameter.h"
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace graph {
enum class PauseMode : std::uint8_t
{
  kQuiesce,
  kDrain,
  kFreeze,
  kSafeHold
};
enum class ExecutionMode : std::uint8_t
{
  kSingleShot,
  kPerInput,
  kStreaming,
  kReducer
};
enum class DependencyCondition : std::uint8_t
{
  kStarted,
  kCompleted,
  kVerified
};
enum class ThreadingModel : std::uint8_t
{
  kSerial,
  kConcurrent
};
enum class DynamicParameterCapability : std::uint8_t
{
  kImmutable,
  kWhilePaused,
  kBetweenTasks
};

enum class ParameterKind : std::uint8_t
{
  kNull,
  kBoolean,
  kInteger,
  kNumber,
  kString,
  kBytes,
  kArray,
  kObject
};

inline const char* ParameterKindName(ParameterKind kind)
{
  switch (kind) {
  case ParameterKind::kNull: return "null";
  case ParameterKind::kBoolean: return "boolean";
  case ParameterKind::kInteger: return "integer";
  case ParameterKind::kNumber: return "number";
  case ParameterKind::kString: return "string";
  case ParameterKind::kBytes: return "bytes";
  case ParameterKind::kArray: return "array";
  case ParameterKind::kObject: return "object";
  }
  return "unknown";
}

inline ParameterKind ParameterKindOf(const ParameterValue& value)
{
  switch (value.storage().index()) {
  case 0: return ParameterKind::kNull;
  case 1: return ParameterKind::kBoolean;
  case 2: return ParameterKind::kInteger;
  case 3: return ParameterKind::kNumber;
  case 4: return ParameterKind::kString;
  case 5: return ParameterKind::kBytes;
  case 6: return ParameterKind::kArray;
  case 7: return ParameterKind::kObject;
  }
  return ParameterKind::kNull;
}

// Introspection metadata for one node parameter, in the spirit of a GStreamer
// property spec: name, value kind, whether Configure requires it, default
// value and a human-readable description.
struct ParameterSpec
{
  std::string    name;
  ParameterKind  kind     = ParameterKind::kString;
  bool           required = false;
  ParameterValue default_value;
  std::string    description;
};

struct DependencySpec
{
  std::string         node_id;
  DependencyCondition condition = DependencyCondition::kCompleted;
};

struct InputPortSpec
{
  std::string port_id;
  bool        required = true;
  Caps        caps;
};

struct OutputPortSpec
{
  std::string port_id;
  Caps        caps;
};

struct NodeDescriptor
{
  std::string                 type_name;
  std::string                 description;
  bool                        is_source = false;
  std::vector<ExecutionMode>  supported_modes;
  std::vector<InputPortSpec>  inputs;
  std::vector<OutputPortSpec> outputs;
  std::vector<ParameterSpec>  parameters;
  std::vector<std::string>    required_capabilities;
  ThreadingModel              threading_model = ThreadingModel::kSerial;
  std::uint32_t               max_concurrency = 1;
  // Zero permits arbitrary fan-in. Task adapters can reject implicit merges.
  std::uint32_t              max_input_edges = 0;
  std::vector<PauseMode>     supported_pause_modes;
  DynamicParameterCapability dynamic_parameter_capability =
    DynamicParameterCapability::kImmutable;
};

struct NodeSpec
{
  std::string                 node_id, type_name;
  ExecutionMode               execution_mode = ExecutionMode::kSingleShot;
  std::vector<DependencySpec> dependencies;
  ParameterMap                parameters;
};

enum class CompletionKind : std::uint8_t
{
  kAllRequiredEndOfStream,
  kAnyEndOfStream,
  kTaskVerified,
  kOperatorAcknowledged,
  kExplicit
};
enum class CompletionOperator : std::uint8_t
{
  kAll,
  kAny
};

struct CompletionCondition
{
  CompletionKind           kind = CompletionKind::kExplicit;
  std::vector<std::string> terminal_ports, task_ids;
  std::string              signal_name;
};

struct CompletionPolicy
{
  CompletionOperator               op = CompletionOperator::kAll;
  std::vector<CompletionCondition> conditions;
  std::chrono::milliseconds        idle_timeout{0};
};

struct GraphSpec
{
  std::uint32_t            schema_version = 0;
  std::string              workflow_id;
  std::uint64_t            revision = 0;
  std::vector<std::string> plugins;
  std::vector<NodeSpec>    nodes;
  std::vector<EdgeSpec>    edges;
  CompletionPolicy         completion;
};

Status ValidateGraphSpec(const GraphSpec& spec);
}   // namespace graph
#endif
