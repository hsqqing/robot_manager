#ifndef GRAPH_PLUGIN_API_V1_H_
#define GRAPH_PLUGIN_API_V1_H_
#include <stdint.h>
#if defined(_WIN32)
#  define GRAPH_CALL __cdecl
#  define GRAPH_PLUGIN_EXPORT __declspec(dllexport)
#else
#  define GRAPH_CALL
#  define GRAPH_PLUGIN_EXPORT __attribute__((visibility("default")))
#endif
#ifdef __cplusplus
extern "C" {
#endif
typedef int32_t graph_status_code;
#define GRAPH_STATUS_OK 0
#define GRAPH_STATUS_INVALID_ARGUMENT 1
#define GRAPH_STATUS_NOT_FOUND 2
#define GRAPH_STATUS_ALREADY_EXISTS 3
#define GRAPH_STATUS_FAILED_PRECONDITION 4
#define GRAPH_STATUS_DEADLINE_EXCEEDED 5
#define GRAPH_STATUS_CANCELLED 6
#define GRAPH_STATUS_ABORTED 7
#define GRAPH_STATUS_UNAVAILABLE 8
#define GRAPH_STATUS_RESOURCE_EXHAUSTED 9
#define GRAPH_STATUS_PERMISSION_DENIED 10
#define GRAPH_STATUS_DEVICE_ERROR 11
#define GRAPH_STATUS_SAFETY_VIOLATION 12
#define GRAPH_STATUS_PLUGIN_ERROR 13
#define GRAPH_STATUS_UNKNOWN_OUTCOME 14
#define GRAPH_STATUS_RECOVERY_REQUIRED 15
#define GRAPH_STATUS_INTERNAL 16
#define GRAPH_STATUS_CLOSED 17

#define GRAPH_EVENT_EOS 0
#define GRAPH_EVENT_FLUSH_START 1
#define GRAPH_EVENT_FLUSH_STOP 2
#define GRAPH_EVENT_CAPS 3
#define GRAPH_EVENT_SEGMENT 4
#define GRAPH_EVENT_SEEK 5
#define GRAPH_EVENT_TAG 6
#define GRAPH_EVENT_STREAM_START 7
#define GRAPH_EVENT_CUSTOM 8

#define GRAPH_EXECUTION_SINGLE_SHOT 0
#define GRAPH_EXECUTION_PER_INPUT 1
#define GRAPH_EXECUTION_STREAMING 2
#define GRAPH_EXECUTION_REDUCER 3
#define GRAPH_THREADING_SERIAL 0
#define GRAPH_THREADING_CONCURRENT 1
#define GRAPH_PAUSE_QUIESCE 0
#define GRAPH_PAUSE_DRAIN 1
#define GRAPH_PAUSE_FREEZE 2
#define GRAPH_PAUSE_SAFE_HOLD 3
#define GRAPH_STOP_USER 0
#define GRAPH_STOP_COMPLETED 1
#define GRAPH_STOP_FAILURE 2
#define GRAPH_STOP_CANCELLED 3
#define GRAPH_STOP_SAFETY 4
#define GRAPH_STOP_SHUTDOWN 5
#define GRAPH_PORT_OPTIONAL 0
#define GRAPH_PORT_REQUIRED 1

#define GRAPH_PARAMETER_NULL 0
#define GRAPH_PARAMETER_BOOLEAN 1
#define GRAPH_PARAMETER_INTEGER 2
#define GRAPH_PARAMETER_NUMBER 3
#define GRAPH_PARAMETER_STRING 4
#define GRAPH_PARAMETER_BYTES 5
#define GRAPH_PARAMETER_ARRAY 6
#define GRAPH_PARAMETER_OBJECT 7

typedef struct graph_string_view
{
  const char* data;
  uint64_t    size;
} graph_string_view;

typedef struct graph_blob_view
{
  const uint8_t* data;
  uint64_t       size;
} graph_blob_view;
typedef struct graph_host_api_v1        graph_host_api_v1;
typedef struct graph_node_vtable_v1     graph_node_vtable_v1;
typedef struct graph_node_context_v1    graph_node_context_v1;
typedef struct graph_node_descriptor_v1 graph_node_descriptor_v1;
typedef struct graph_buffer_view_v1     graph_buffer_view_v1;
typedef struct graph_event_view_v1      graph_event_view_v1;
typedef void*(GRAPH_CALL* graph_alloc_fn)(uint64_t, void*);
typedef void(GRAPH_CALL* graph_free_fn)(void*, void*);
typedef void(GRAPH_CALL* graph_log_fn)(void*, uint32_t, graph_string_view);
typedef int64_t(GRAPH_CALL* graph_now_ns_fn)(void*);
typedef graph_status_code(GRAPH_CALL* graph_emit_buffer_fn)(
  void*, uint32_t, const graph_buffer_view_v1*);
typedef graph_status_code(GRAPH_CALL* graph_send_event_fn)(
  void*, uint32_t, const graph_event_view_v1*);
typedef graph_status_code(GRAPH_CALL* graph_register_node_fn)(
  const graph_host_api_v1*,
  graph_string_view,
  const graph_node_descriptor_v1*,
  const graph_node_vtable_v1*,
  void*);

typedef struct graph_port_descriptor_v1
{
  graph_string_view        port_id;
  const graph_string_view* caps;
  uint32_t                 caps_count;
  uint32_t                 policy;
} graph_port_descriptor_v1;

/* Introspection metadata for one node parameter. default_json is the
   default value encoded as JSON (empty blob means "no default"). */
typedef struct graph_parameter_descriptor_v1
{
  graph_string_view name;
  graph_string_view description;
  graph_blob_view   default_json;
  uint32_t          kind;
  uint32_t          required;
} graph_parameter_descriptor_v1;

struct graph_node_descriptor_v1
{
  uint32_t                        struct_size, abi_version, reserved[2];
  uint32_t                        execution_modes_mask;
  const graph_port_descriptor_v1* inputs;
  uint32_t                        input_count;
  const graph_port_descriptor_v1* outputs;
  uint32_t                        output_count;
  uint32_t                        threading_model, max_concurrency;
  uint32_t          pause_modes_mask, dynamic_parameter_capability;
  graph_string_view description;
  const graph_parameter_descriptor_v1* parameters;
  uint32_t                             parameter_count;
  /* Zero allows unrestricted fan-in. */
  uint32_t max_input_edges;
};

struct graph_host_api_v1
{
  uint32_t               struct_size, abi_version, reserved[2];
  void*                  context;
  graph_alloc_fn         alloc;
  graph_free_fn          free;
  graph_register_node_fn register_node;
  graph_log_fn           log;
  graph_now_ns_fn        now_ns;
};

struct graph_node_context_v1
{
  uint32_t          struct_size, abi_version, reserved[2];
  graph_string_view workflow_id, node_id;
  uint32_t          cancelled;
  /* Live cancellation during a blocking callback. */
  void* cancellation_context;
  uint32_t(GRAPH_CALL* is_cancelled)(void*);
  /* Application interfaces, independent of serialized parameters.
     The returned C interface is immutable and owned by the workflow. */
  void* services_context;
  const void*(GRAPH_CALL* resolve_service)(void*, graph_string_view, uint32_t);
};

#define GRAPH_PAYLOAD_BYTES 0
#define GRAPH_PAYLOAD_UTF8 1
#define GRAPH_PAYLOAD_PARAMETER_JSON 2

struct graph_buffer_view_v1
{
  uint32_t          struct_size, abi_version, reserved[2];
  graph_string_view type_id, stream_id, trace_id;
  uint32_t          schema_version, payload_type;
  uint64_t          sequence;
  int64_t           timestamp_ns, duration_ns;
  graph_blob_view   metadata_json, payload;
};

struct graph_event_view_v1
{
  uint32_t          struct_size, abi_version, reserved[2];
  uint32_t          type, reserved_type;
  graph_string_view stream_id;
  uint64_t          sequence;
  int64_t           timestamp_ns;
  graph_blob_view   fields_json;
};

struct graph_node_vtable_v1
{
  uint32_t struct_size, abi_version, reserved[2];
  graph_status_code(GRAPH_CALL* create)(void*, graph_blob_view, void**);
  graph_status_code(GRAPH_CALL* configure)(void*, void*, graph_blob_view);
  graph_status_code(GRAPH_CALL* prepare)(void*,
                                         void*,
                                         const graph_node_context_v1*);
  graph_status_code(GRAPH_CALL* start)(void*,
                                       void*,
                                       const graph_node_context_v1*);
  graph_status_code(GRAPH_CALL* event)(void*,
                                       void*,
                                       const graph_node_context_v1*,
                                       const graph_event_view_v1*,
                                       graph_send_event_fn,
                                       void*);
  graph_status_code(GRAPH_CALL* pause)(void*,
                                       void*,
                                       const graph_node_context_v1*,
                                       uint32_t);
  graph_status_code(GRAPH_CALL* resume)(void*,
                                        void*,
                                        const graph_node_context_v1*);
  graph_status_code(GRAPH_CALL* stop)(
    void*, void*, const graph_node_context_v1*, uint32_t, uint64_t);
  graph_status_code(GRAPH_CALL* destroy)(void*, void*);
  /* The host and plugins use this complete layout. */
  graph_status_code(GRAPH_CALL* produce)(void*,
                                         void*,
                                         const graph_node_context_v1*,
                                         graph_emit_buffer_fn,
                                         void*,
                                         graph_send_event_fn,
                                         void*);
  graph_status_code(GRAPH_CALL* chain_with_events)(void*,
                                                   void*,
                                                   const graph_node_context_v1*,
                                                   uint32_t,
                                                   const graph_buffer_view_v1*,
                                                   graph_emit_buffer_fn,
                                                   void*,
                                                   graph_send_event_fn,
                                                   void*);
  /* Optional diagnostics for the most recent callback on the calling thread.
     Borrowed until the next callback on that thread; the host copies it now. */
  graph_string_view(GRAPH_CALL* last_error)(void*, void*);
};

typedef struct graph_plugin_descriptor_v1
{
  uint32_t struct_size, abi_version, min_host_abi, max_host_abi, reserved[4];
  graph_string_view plugin_name, plugin_version;
  void*             plugin_context;
  graph_status_code(GRAPH_CALL* register_types)(const graph_host_api_v1*,
                                                void*);
  graph_status_code(GRAPH_CALL* shutdown)(void*);
} graph_plugin_descriptor_v1;

GRAPH_PLUGIN_EXPORT graph_status_code GRAPH_CALL
graph_plugin_init_v1(const graph_host_api_v1*, graph_plugin_descriptor_v1*);
#ifdef __cplusplus
}
#endif
#endif
