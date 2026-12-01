#include "graph/plugin/abi/plugin_api.h"
#include <cstddef>
#include <algorithm>
#include <cctype>
#include <nlohmann/json.hpp>
#include <string>

namespace {
#define GRAPH_STR_LIT(text) {text, sizeof(text) - 1}

struct PluginState { const graph_host_api_v1* host = nullptr; };
struct EchoNode {
  std::string prefix;
  std::string workflow_id;
  std::string node_id;
  bool uppercase = false;
  bool prepared = false;
  bool running = false;
  bool paused = false;
  uint32_t pause_mode = 0;
  uint32_t stop_reason = 0;
  uint64_t stop_deadline_ns = 0;
  uint64_t processed_buffers = 0;
};

bool ValidContext(const graph_node_context_v1* context) {
  return context && context->struct_size == sizeof(graph_node_context_v1) &&
         context->abi_version == 1 && context->workflow_id.data &&
         context->node_id.data;
}

graph_status_code ApplyConfiguration(EchoNode* node, graph_blob_view blob) {
  if (!node || (!blob.data && blob.size != 0))
    return GRAPH_STATUS_INVALID_ARGUMENT;
  try {
    const auto json = blob.size == 0
                          ? nlohmann::json::object()
                          : nlohmann::json::parse(blob.data,
                                                  blob.data + blob.size);
    if (!json.is_object() ||
        (json.contains("prefix") && !json["prefix"].is_string()) ||
        (json.contains("uppercase") && !json["uppercase"].is_boolean()))
      return GRAPH_STATUS_INVALID_ARGUMENT;
    node->prefix = json.value("prefix", "");
    node->uppercase = json.value("uppercase", false);
    return GRAPH_STATUS_OK;
  } catch (...) {
    return GRAPH_STATUS_INVALID_ARGUMENT;
  }
}

graph_status_code Create(void* plugin_context, graph_blob_view initial_config,
                         void** instance) {
  if (!plugin_context || !instance) return GRAPH_STATUS_INVALID_ARGUMENT;
  auto* node = new EchoNode;
  const auto status = ApplyConfiguration(node, initial_config);
  if (status != GRAPH_STATUS_OK) { delete node; return status; }
  *instance = node;
  return status;
}
graph_status_code Configure(void* plugin_context, void* instance,
                            graph_blob_view configuration) {
  if (!plugin_context || !instance) return GRAPH_STATUS_INVALID_ARGUMENT;
  auto* node = static_cast<EchoNode*>(instance);
  if (node->prepared) return GRAPH_STATUS_FAILED_PRECONDITION;
  return ApplyConfiguration(node, configuration);
}
graph_status_code Prepare(void* plugin_context, void* instance,
                          const graph_node_context_v1* context) {
  if (!plugin_context || !instance || !ValidContext(context))
    return GRAPH_STATUS_INVALID_ARGUMENT;
  auto* node = static_cast<EchoNode*>(instance);
  node->workflow_id.assign(context->workflow_id.data, context->workflow_id.size);
  node->node_id.assign(context->node_id.data, context->node_id.size);
  node->prepared = true;
  return GRAPH_STATUS_OK;
}
graph_status_code Start(void* plugin_context, void* instance,
                        const graph_node_context_v1* context) {
  if (!plugin_context || !instance || !ValidContext(context))
    return GRAPH_STATUS_INVALID_ARGUMENT;
  auto* node = static_cast<EchoNode*>(instance);
  if (!node->prepared || context->cancelled)
    return GRAPH_STATUS_FAILED_PRECONDITION;
  node->running = true;
  node->paused = false;
  auto* plugin = static_cast<PluginState*>(plugin_context);
  if (plugin->host->log)
    plugin->host->log(plugin->host->context, 1, {"demo.echo started", 17});
  return GRAPH_STATUS_OK;
}
graph_status_code ChainWithEvents(void* plugin_context, void* instance,
                                  const graph_node_context_v1* context,
                                  uint32_t,
                                  const graph_buffer_view_v1* buffer,
                                  graph_emit_buffer_fn emit, void* emit_context,
                                  graph_send_event_fn, void*) {
  if (!plugin_context || !instance || !ValidContext(context) ||
      context->cancelled || !buffer || !emit ||
      buffer->struct_size != sizeof(*buffer) || buffer->abi_version != 1 || buffer->payload_type != GRAPH_PAYLOAD_UTF8)
    return GRAPH_STATUS_INVALID_ARGUMENT;
  auto* node = static_cast<EchoNode*>(instance);
  if (!node->running || node->paused) return GRAPH_STATUS_FAILED_PRECONDITION;
  std::string text(reinterpret_cast<const char*>(buffer->payload.data),
                   buffer->payload.size);
  if (node->uppercase)
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) {
      return static_cast<char>(std::toupper(c));
    });
  text = node->prefix + text;
  graph_buffer_view_v1 output = *buffer;
  output.payload = {reinterpret_cast<const uint8_t*>(text.data()), text.size()};
  ++node->processed_buffers;
  return emit(emit_context, 1, &output);
}
graph_status_code Event(void* plugin_context, void* instance,
                        const graph_node_context_v1* context,
                        const graph_event_view_v1* event,
                        graph_send_event_fn send_event,
                        void* send_context) {
  if (!plugin_context || !instance || !ValidContext(context) ||
      context->cancelled || !event || !send_event)
    return GRAPH_STATUS_INVALID_ARGUMENT;
  const auto* node = static_cast<EchoNode*>(instance);
  if (!node->running) return GRAPH_STATUS_FAILED_PRECONDITION;
  return send_event(send_context, 1, event);
}
graph_status_code Pause(void* plugin_context, void* instance,
                        const graph_node_context_v1* context,
                        uint32_t pause_mode) {
  if (!plugin_context || !instance || !ValidContext(context) ||
      pause_mode > GRAPH_PAUSE_SAFE_HOLD)
    return GRAPH_STATUS_INVALID_ARGUMENT;
  auto* node = static_cast<EchoNode*>(instance);
  if (!node->running) return GRAPH_STATUS_FAILED_PRECONDITION;
  node->paused = true;
  node->pause_mode = pause_mode;
  return GRAPH_STATUS_OK;
}
graph_status_code Resume(void* plugin_context, void* instance,
                         const graph_node_context_v1* context) {
  if (!plugin_context || !instance || !ValidContext(context))
    return GRAPH_STATUS_INVALID_ARGUMENT;
  auto* node = static_cast<EchoNode*>(instance);
  if (!node->running || !node->paused) return GRAPH_STATUS_FAILED_PRECONDITION;
  node->paused = false;
  return GRAPH_STATUS_OK;
}
graph_status_code Stop(void* plugin_context, void* instance,
                       const graph_node_context_v1* context,
                       uint32_t stop_reason, uint64_t deadline_ns) {
  if (!plugin_context || !instance || !ValidContext(context) ||
      stop_reason > GRAPH_STOP_SHUTDOWN)
    return GRAPH_STATUS_INVALID_ARGUMENT;
  auto* node = static_cast<EchoNode*>(instance);
  node->stop_reason = stop_reason;
  node->stop_deadline_ns = deadline_ns;
  node->running = false;
  node->paused = false;
  return GRAPH_STATUS_OK;
}
graph_status_code Destroy(void* plugin_context, void* instance) {
  if (!plugin_context) return GRAPH_STATUS_INVALID_ARGUMENT;
  delete static_cast<EchoNode*>(instance);
  return GRAPH_STATUS_OK;
}

const graph_node_vtable_v1 kVtable = [] {
  graph_node_vtable_v1 table{};
  table.struct_size = sizeof(table);
  table.abi_version = 1;
  table.create = Create;
  table.configure = Configure;
  table.prepare = Prepare;
  table.start = Start;
  table.event = Event;
  table.pause = Pause;
  table.resume = Resume;
  table.stop = Stop;
  table.destroy = Destroy;
  table.chain_with_events = ChainWithEvents;
  return table;
}();
const graph_string_view kCaps[] = {{"text/plain", 10}};
const graph_port_descriptor_v1 kInputs[] = {
    {{"in", 2}, kCaps, 1, GRAPH_PORT_REQUIRED}};
const graph_port_descriptor_v1 kOutputs[] = {
    {{"out", 3}, kCaps, 1, GRAPH_PORT_OPTIONAL}};
const graph_parameter_descriptor_v1 kParameters[] = {
    {GRAPH_STR_LIT("prefix"), GRAPH_STR_LIT("Text prepended to the payload"),
     {(const uint8_t*)"\"\"", 2}, GRAPH_PARAMETER_STRING, 0},
    {GRAPH_STR_LIT("uppercase"),
     GRAPH_STR_LIT("Convert the payload to uppercase when true"),
     {(const uint8_t*)"true", 4}, GRAPH_PARAMETER_BOOLEAN, 0}};
const graph_node_descriptor_v1 kDescriptor = {
    sizeof(graph_node_descriptor_v1), 1, {0, 0},
    1u << GRAPH_EXECUTION_STREAMING, kInputs, 1, kOutputs, 1,
    GRAPH_THREADING_SERIAL, 1, 1u << GRAPH_PAUSE_QUIESCE, 0,
    GRAPH_STR_LIT("Echoes text buffers with a prefix and optional uppercasing"),
    kParameters, 2};
PluginState kPluginState;

graph_status_code RegisterTypes(const graph_host_api_v1* host,
                                void* plugin_context) {
  if (!host || plugin_context != &kPluginState || !host->register_node)
    return GRAPH_STATUS_INVALID_ARGUMENT;
  return host->register_node(host, {"demo.echo", 9}, &kDescriptor, &kVtable,
                             &kPluginState);
}
}  // namespace

extern "C" GRAPH_PLUGIN_EXPORT graph_status_code GRAPH_CALL
graph_plugin_init_v1(const graph_host_api_v1* host,
                     graph_plugin_descriptor_v1* descriptor) {
  if (!host || !descriptor || !host->register_node ||
      host->struct_size != sizeof(graph_host_api_v1) || host->abi_version != 1)
    return GRAPH_STATUS_INVALID_ARGUMENT;
  kPluginState.host = host;
  *descriptor = {sizeof(graph_plugin_descriptor_v1), 1, 1, 1, {0, 0, 0, 0},
                 {"echo", 4}, {"1.0.0", 5}, &kPluginState,
                 &RegisterTypes, nullptr};
  return GRAPH_STATUS_OK;
}
