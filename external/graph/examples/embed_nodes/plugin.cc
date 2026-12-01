// Demo node plugin for the embedding API smoke test and the Go example.
// Pure C ABI (only plugin_api.h; no graph_core linkage) so it can be loaded
// by libgraph regardless of the host language.
//
// Registers one node type:
//
//   demo.upper  (streaming)  UTF-8 text in -> uppercased text out, with the
//                            text length attached to metadata as "length".
//
// Build: cmake target graph_demo_nodes -> libgraph_demo_nodes.so
// Load:  list the .so path in the pipeline JSON "plugins" array.

#include "graph/plugin/abi/plugin_api.h"

#include <algorithm>
#include <cctype>
#include <nlohmann/json.hpp>
#include <string>

namespace {

#define GRAPH_STR_LIT(text) {text, sizeof(text) - 1}

struct UpperNode
{
  bool running = false;
};

bool ValidContext(const graph_node_context_v1* context)
{
  return context && context->struct_size == sizeof(graph_node_context_v1) &&
         context->abi_version == 1 && context->workflow_id.data &&
         context->node_id.data;
}

graph_status_code Create(void*, graph_blob_view, void** instance)
{
  if (!instance) return GRAPH_STATUS_INVALID_ARGUMENT;
  *instance = new UpperNode();
  return GRAPH_STATUS_OK;
}

graph_status_code Destroy(void*, void* instance)
{
  delete static_cast<UpperNode*>(instance);
  return GRAPH_STATUS_OK;
}

graph_status_code Start(void*, void* instance,
                        const graph_node_context_v1* context)
{
  if (!instance || !ValidContext(context))
    return GRAPH_STATUS_INVALID_ARGUMENT;
  static_cast<UpperNode*>(instance)->running = true;
  return GRAPH_STATUS_OK;
}

graph_status_code ChainWithEvents(void*, void* instance,
                                  const graph_node_context_v1* context,
                                  uint32_t,
                                  const graph_buffer_view_v1* buffer,
                                  graph_emit_buffer_fn emit, void* emit_context,
                                  graph_send_event_fn, void*) {
  if (!instance || !ValidContext(context) || context->cancelled || !buffer ||
      !emit || buffer->struct_size != sizeof(*buffer) || buffer->abi_version != 1 ||
      buffer->payload_type != GRAPH_PAYLOAD_UTF8)
    return GRAPH_STATUS_INVALID_ARGUMENT;
  auto* node = static_cast<UpperNode*>(instance);
  if (!node->running) return GRAPH_STATUS_FAILED_PRECONDITION;

  std::string text(reinterpret_cast<const char*>(buffer->payload.data),
                   buffer->payload.size);
  std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) {
    return static_cast<char>(std::toupper(c));
  });

  // Attach the text length to the metadata object passed in by the host.
  std::string metadata;
  try {
    auto json = buffer->metadata_json.size > 0
                    ? nlohmann::json::parse(buffer->metadata_json.data,
                                            buffer->metadata_json.data +
                                                buffer->metadata_json.size)
                    : nlohmann::json::object();
    if (!json.is_object()) return GRAPH_STATUS_INVALID_ARGUMENT;
    json["length"] = static_cast<std::int64_t>(buffer->payload.size);
    metadata = json.dump();
  } catch (...) {
    return GRAPH_STATUS_INVALID_ARGUMENT;
  }

  graph_buffer_view_v1 output = *buffer;
  output.metadata_json = {reinterpret_cast<const uint8_t*>(metadata.data()),
                          metadata.size()};
  output.payload = {reinterpret_cast<const uint8_t*>(text.data()), text.size()};
  return emit(emit_context, 1, &output);
}

graph_status_code Event(void*,
                        void* instance,
                        const graph_node_context_v1* context,
                        const graph_event_view_v1* event,
                        graph_send_event_fn send_event,
                        void* send_context)
{
  if (!instance || !ValidContext(context) || !event || !send_event)
    return GRAPH_STATUS_INVALID_ARGUMENT;
  return send_event(send_context, 1, event);
}

graph_status_code Pause(void*, void* instance,
                        const graph_node_context_v1* context, uint32_t)
{
  if (!instance || !ValidContext(context)) return GRAPH_STATUS_INVALID_ARGUMENT;
  return GRAPH_STATUS_OK;
}

graph_status_code Resume(void*, void* instance,
                         const graph_node_context_v1* context)
{
  if (!instance || !ValidContext(context)) return GRAPH_STATUS_INVALID_ARGUMENT;
  return GRAPH_STATUS_OK;
}

graph_status_code Stop(void*, void* instance,
                       const graph_node_context_v1* context, uint32_t,
                       uint64_t)
{
  if (!instance || !ValidContext(context)) return GRAPH_STATUS_INVALID_ARGUMENT;
  static_cast<UpperNode*>(instance)->running = false;
  return GRAPH_STATUS_OK;
}

const graph_node_vtable_v1 kVtable = [] {
  graph_node_vtable_v1 table{};
  table.struct_size = sizeof(table);
  table.abi_version = 1;
  table.create = Create;
  table.configure = nullptr;
  table.prepare = nullptr;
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

const graph_node_descriptor_v1 kDescriptor = {
    sizeof(graph_node_descriptor_v1), 1, {0, 0},
    1u << GRAPH_EXECUTION_STREAMING, kInputs, 1, kOutputs, 1,
    GRAPH_THREADING_SERIAL, 1, 1u << GRAPH_PAUSE_QUIESCE, 0,
    GRAPH_STR_LIT("Uppercases UTF-8 text and reports the length in metadata"),
    nullptr, 0};

graph_status_code RegisterTypes(const graph_host_api_v1* host, void*)
{
  if (!host || !host->register_node) return GRAPH_STATUS_INVALID_ARGUMENT;
  return host->register_node(host, {"demo.upper", 10}, &kDescriptor, &kVtable,
                             nullptr);
}

}   // namespace

extern "C" GRAPH_PLUGIN_EXPORT graph_status_code GRAPH_CALL
graph_plugin_init_v1(const graph_host_api_v1* host,
                     graph_plugin_descriptor_v1* descriptor)
{
  if (!host || !descriptor || !host->register_node ||
      host->struct_size != sizeof(graph_host_api_v1) || host->abi_version != 1)
    return GRAPH_STATUS_INVALID_ARGUMENT;
  *descriptor = {sizeof(graph_plugin_descriptor_v1), 1, 1, 1, {0, 0, 0, 0},
                 {"graph.demo.nodes", 16},
                 {"1.0.0", 5}, nullptr, &RegisterTypes, nullptr};
  return GRAPH_STATUS_OK;
}
