#ifndef GRAPH_EMBED_API_H_
#define GRAPH_EMBED_API_H_

/* Embedding API v1: a pure-C facade over graph_core for host applications
   that only orchestrate a pipeline from another language (Go, Java, Python,
   ...) and never implement nodes themselves. Node types come from the host
   registry: types registered in-process at runtime creation plus C ABI
   plugins listed in the pipeline JSON ("plugins").

   Design rules:
   - Pure function calls only. No callbacks cross the language boundary;
     outputs and bus messages are polled with bounded (or infinite) waits.
   - Buffer and event views reuse the plugin ABI v1 types
     (graph/plugin/abi/plugin_api.h), including the GRAPH_PAYLOAD_* markers:
     only bytes, UTF-8 text, and parameter-JSON payloads cross the boundary.
   - Every fallible call reports through an optional graph_error_info*
     (pass NULL to ignore). Codes are the GRAPH_STATUS_* values.
   - Deadline parameters are milliseconds relative to the call. 0 means "do
     not wait"; GRAPH_WAIT_INFINITE waits unbounded. */

#include "graph/plugin/abi/plugin_api.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct graph_runtime  graph_runtime;
typedef struct graph_workflow graph_workflow;

/* Mirrors graph::WorkflowState. */
#define GRAPH_STATE_CREATED 0
#define GRAPH_STATE_PREPARED 1
#define GRAPH_STATE_RUNNING 2
#define GRAPH_STATE_PAUSING 3
#define GRAPH_STATE_PAUSED 4
#define GRAPH_STATE_RESUMING 5
#define GRAPH_STATE_DRAINING 6
#define GRAPH_STATE_STOPPING 7
#define GRAPH_STATE_COMPLETED 8
#define GRAPH_STATE_FAILED 9
#define GRAPH_STATE_ABORTED 10
#define GRAPH_STATE_SAFE_STOPPED 11
#define GRAPH_STATE_RECOVERY_REQUIRED 12

#define GRAPH_WAIT_INFINITE 0xFFFFFFFFFFFFFFFFull

/* Detailed error report for one failed call. code is a GRAPH_STATUS_* value
   (0 = success) and message is a NUL-terminated detail string. */
typedef struct graph_error_info
{
  int32_t code;
  char    message[256];
} graph_error_info;

/* One result frame read from a graph.embed.sink node. Every view points into
   a single allocation owned by the handle; copy the data out and release the
   handle with graph_output_frame_release. */
typedef struct graph_output_frame
{
  graph_string_view type_id, stream_id, trace_id;
  uint32_t          schema_version;
  uint32_t          payload_type; /* GRAPH_PAYLOAD_BYTES/UTF8/PARAMETER_JSON */
  uint64_t          sequence;
  int64_t           timestamp_ns, duration_ns;
  graph_blob_view   metadata_json; /* UTF-8 JSON object */
  graph_blob_view   payload;
} graph_output_frame;

void graph_output_frame_release(graph_output_frame* frame);

/* One observability record polled from the MessageBus bridge. The runtime
   forwards the built-in topics (workflow/state, node/state, node/error) into
   a bounded ring; poll with graph_runtime_poll_message. Same single-
   allocation lifetime rule as graph_output_frame. */
typedef struct graph_bus_message
{
  graph_string_view topic, graph_id, node_id, trace_id;
  int32_t           status_code;
  graph_string_view status_message;
  graph_blob_view   attributes_json; /* UTF-8 JSON object */
} graph_bus_message;

void graph_bus_message_release(graph_bus_message* message);

/* Runtime lifecycle. A runtime owns one node registry, one message bus, and
   the built-in "graph.embed.sink" node type. Destroying the runtime stops
   and releases every workflow still alive on it. */
graph_runtime* graph_runtime_create(void);
void           graph_runtime_destroy(graph_runtime*);

/* Load a pipeline JSON text (or file), validate it, and build a workflow.
   Node types are resolved against the runtime registry; plugin entries in
   the JSON are loaded through the C ABI plugin loader. */
graph_status_code graph_runtime_load_json(graph_runtime*    runtime,
                                          const char*       json_text,
                                          uint64_t          json_size,
                                          graph_workflow**  out_workflow,
                                          graph_error_info* error);
graph_status_code graph_runtime_load_json_file(graph_runtime*    runtime,
                                               const char*       path,
                                               graph_workflow**  out_workflow,
                                               graph_error_info* error);

/* Workflow control. */
graph_status_code graph_workflow_start(graph_workflow*   workflow,
                                       graph_error_info* error);
graph_status_code graph_workflow_pause(graph_workflow*   workflow,
                                       uint32_t          pause_mode,
                                       graph_error_info* error);
graph_status_code graph_workflow_resume(graph_workflow*   workflow,
                                        graph_error_info* error);
graph_status_code graph_workflow_stop(graph_workflow*   workflow,
                                      uint32_t          stop_reason,
                                      graph_error_info* error);
graph_status_code graph_workflow_signal(graph_workflow*   workflow,
                                        const char*       signal_name,
                                        graph_error_info* error);
graph_status_code graph_workflow_state(graph_workflow* workflow,
                                       int32_t*        out_state);
/* Waits for a terminal state; out_state always receives the current state.
   Returns GRAPH_STATUS_DEADLINE_EXCEEDED on timeout. */
graph_status_code graph_workflow_wait(graph_workflow*   workflow,
                                      uint64_t          deadline_ms,
                                      int32_t*          out_state,
                                      graph_error_info* error);
/* Stops the workflow (user reason) and releases it. */
void graph_workflow_destroy(graph_workflow* workflow);

/* External input. buffer is a plugin-ABI buffer view; its metadata must be a
   JSON object and its payload one of the three GRAPH_PAYLOAD_* forms. */
graph_status_code graph_workflow_push_buffer(graph_workflow* workflow,
                                             const char*     node_id,
                                             const char*     input_port,
                                             const graph_buffer_view_v1* buffer,
                                             uint64_t          deadline_ms,
                                             graph_error_info* error);
/* External stream control, typically EOS (GRAPH_EVENT_EOS) to end the input
   stream of the first processing node. */
graph_status_code graph_workflow_send_event(graph_workflow* workflow,
                                            const char*     node_id,
                                            const char*     input_port,
                                            const graph_event_view_v1* event,
                                            uint64_t          deadline_ms,
                                            graph_error_info* error);

/* Reads the next frame buffered by a graph.embed.sink node of this workflow
   (the sink is identified by its node id in the pipeline JSON). Frames are
   available in stream order; after the sink observed EOS the call drains the
   remaining frames and then returns GRAPH_STATUS_CLOSED to mark the end of
   the stream. GRAPH_STATUS_NOT_FOUND means the sink has not started yet. */
graph_status_code graph_workflow_read_output(graph_workflow*      workflow,
                                             const char*          sink_node_id,
                                             uint64_t             deadline_ms,
                                             graph_output_frame** out_frame,
                                             graph_error_info*    error);

graph_status_code graph_runtime_poll_message(graph_runtime*      runtime,
                                             uint64_t            deadline_ms,
                                             graph_bus_message** out_message,
                                             graph_error_info*   error);

#ifdef __cplusplus
}   // extern "C"
#endif
#endif   // GRAPH_EMBED_API_H_
