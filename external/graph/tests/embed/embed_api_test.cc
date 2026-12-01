// Embedding API smoke test: drives a pipeline through the pure-C facade the
// way a non-C++ host would — load JSON, start, push buffers, send EOS, poll
// a graph.embed.sink node for results, wait for completion, and observe the
// message ring.
//
// argv[1] is the path to libgraph_demo_nodes.so (the demo.upper C ABI plugin).

#include "graph/embed/embed_api.h"

#include "tests/support/test.h"

#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr std::uint64_t kSecondMs = 1000;

std::string JsonPipeline(const std::string& plugin_path)
{
  return R"({
    "schema_version": 1,
    "workflow_id": "embed-smoke",
    "plugins": [")" + plugin_path + R"("],
    "nodes": [
      {"id": "upper", "type": "demo.upper", "execution_mode": "streaming"},
      {"id": "result", "type": "graph.embed.sink", "execution_mode":
       "streaming", "parameters": {"queue_capacity": 16}}
    ],
    "edges": [
      {"from": {"node": "upper", "port": "out"},
       "to": {"node": "result", "port": "in"},
       "caps": ["text/plain"],
       "queue": {"backpressure": "block", "capacity": 4}}
    ],
    "completion": {
      "op": "all",
      "idle_timeout_ms": 0,
      "conditions": [
        {"kind": "all_required_eos", "terminal_ports": ["result.out"]}
      ]
    }
  })";
}

void PushText(graph_workflow* workflow,
              const char*     text,
              std::uint64_t   sequence)
{
  graph_buffer_view_v1 view{};
  view.struct_size    = sizeof(view);
  view.abi_version    = 1;
  view.type_id        = {"text/plain", 10};
  view.stream_id      = {"smoke", 5};
  view.payload_type   = GRAPH_PAYLOAD_UTF8;
  view.sequence       = sequence;
  view.timestamp_ns   = static_cast<std::int64_t>(sequence);
  view.payload        = {reinterpret_cast<const std::uint8_t*>(text),
                         std::strlen(text)};
  graph_error_info    error{};
  const graph_status_code code = graph_workflow_push_buffer(
    workflow, "upper", "in", &view, kSecondMs, &error);
  if (code != GRAPH_STATUS_OK)
    ::graph::test::Fail("push_buffer", __FILE__, __LINE__, error.message);
}

void SendEos(graph_workflow* workflow)
{
  graph_event_view_v1   view{};
  view.struct_size = sizeof(view);
  view.abi_version = 1;
  view.type        = GRAPH_EVENT_EOS;
  view.stream_id   = {"smoke", 5};
  graph_error_info error{};
  const graph_status_code code =
    graph_workflow_send_event(workflow, "upper", "in", &view, kSecondMs,
                              &error);
  if (code != GRAPH_STATUS_OK)
    ::graph::test::Fail("send_event", __FILE__, __LINE__, error.message);
}

std::string ViewText(const graph_string_view& view)
{
  return view.data ? std::string(view.data, view.size) : std::string();
}

std::string ViewText(const graph_blob_view& view)
{
  return view.data ? std::string(reinterpret_cast<const char*>(view.data),
                                 view.size)
                   : std::string();
}

void ExpectViewText(const graph_string_view& view, const char* expected)
{
  const auto actual = ViewText(view);
  if (actual != expected)
    ::graph::test::Fail(expected, __FILE__, __LINE__, actual);
}

void ExpectViewText(const graph_blob_view& view, const char* expected)
{
  const auto actual = ViewText(view);
  if (actual != expected)
    ::graph::test::Fail(expected, __FILE__, __LINE__, actual);
}

std::string g_plugin_path;

void Suite()
{
  graph_runtime* runtime = graph_runtime_create();
  GRAPH_EXPECT_TRUE(runtime != nullptr);

  graph_workflow*  workflow = nullptr;
  graph_error_info error{};
  const auto       pipeline_text = JsonPipeline(g_plugin_path);
  GRAPH_EXPECT_EQ(graph_runtime_load_json(runtime,
                                          pipeline_text.data(),
                                          pipeline_text.size(),
                                          &workflow,
                                          &error),
                  GRAPH_STATUS_OK);
  GRAPH_EXPECT_TRUE(workflow != nullptr);

  GRAPH_EXPECT_EQ(graph_workflow_start(workflow, &error), GRAPH_STATUS_OK);

  // Push three UTF-8 buffers, then end the input stream.
  PushText(workflow, "alpha", 1);
  PushText(workflow, "beta", 2);
  PushText(workflow, "gamma", 3);
  SendEos(workflow);

  // Drain the sink: three uppercased frames, then end-of-stream.
  const char* expected_text[] = {"ALPHA", "BETA", "GAMMA"};
  for (std::size_t index = 0; index < 3; ++index)
  {
    graph_output_frame* frame = nullptr;
    GRAPH_EXPECT_EQ(graph_workflow_read_output(workflow,
                                               "result",
                                               kSecondMs,
                                               &frame,
                                               &error),
                    GRAPH_STATUS_OK);
    GRAPH_EXPECT_TRUE(frame != nullptr);
    ExpectViewText(frame->type_id, "text/plain");
    ExpectViewText(frame->payload, expected_text[index]);
    GRAPH_EXPECT_EQ(frame->payload_type, GRAPH_PAYLOAD_UTF8);
    GRAPH_EXPECT_EQ(frame->sequence, static_cast<std::uint64_t>(index + 1));
    // The demo plugin reports the payload length in metadata.
    const auto metadata = ViewText(frame->metadata_json);
    GRAPH_EXPECT_TRUE(metadata.find("\"length\"") != std::string::npos);
    graph_output_frame_release(frame);
  }
  graph_output_frame* end_frame = nullptr;
  GRAPH_EXPECT_EQ(graph_workflow_read_output(workflow,
                                             "result",
                                             kSecondMs,
                                             &end_frame,
                                             &error),
                  GRAPH_STATUS_CLOSED);

  // EOS reached the terminal port, so the workflow completes on its own.
  std::int32_t state = 0;
  GRAPH_EXPECT_EQ(graph_workflow_wait(workflow, 5 * kSecondMs, &state, &error),
                  GRAPH_STATUS_OK);
  GRAPH_EXPECT_EQ(state, GRAPH_STATE_COMPLETED);

  // The observability ring should have recorded the state transitions.
  bool saw_running   = false;
  bool saw_completed = false;
  for (;;)
  {
    graph_bus_message* message  = nullptr;
    const auto         code     = graph_runtime_poll_message(runtime,
                                                   100,
                                                   &message,
                                                   &error);
    if (code != GRAPH_STATUS_OK) break;
    const auto topic      = ViewText(message->topic);
    const auto attributes = ViewText(message->attributes_json);
    if (topic == "workflow/state")
    {
      if (attributes.find("running") != std::string::npos) saw_running = true;
      if (attributes.find("completed") != std::string::npos)
        saw_completed = true;
    }
    graph_bus_message_release(message);
  }
  GRAPH_EXPECT_TRUE(saw_running);
  GRAPH_EXPECT_TRUE(saw_completed);

  graph_workflow_destroy(workflow);
  graph_runtime_destroy(runtime);
}

}   // namespace

int main(int argc, char** argv)
{
  if (argc < 2)
  {
    std::cerr << "usage: graph_test_embed <libgraph_demo_nodes.so>\n";
    return 1;
  }
  g_plugin_path = argv[1];
  return ::graph::test::Run("embed_api", &Suite);
}
