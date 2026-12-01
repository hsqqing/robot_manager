#include "graph/embed/embed_api.h"

#include "graph/model/graph_loader.h"
#include "graph/runtime/node_runner.h"
#include "graph/runtime/workflow_runtime.h"

#include <algorithm>
#include <any>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace {

using Json = nlohmann::json;
using graph::Buffer;
using graph::BufferPtr;
using graph::Deadline;
using graph::Event;
using graph::EventType;
using graph::Message;
using graph::ParameterKind;
using graph::ParameterMap;
using graph::ParameterObject;
using graph::ParameterValue;
using graph::Status;
using graph::StatusCode;
using graph::StatusOr;

constexpr auto kMaxWait = std::chrono::hours(24) * 365 * 100;

Deadline DeadlineAfterMs(std::uint64_t deadline_ms)
{
  const auto now = std::chrono::steady_clock::now();
  if (deadline_ms == GRAPH_WAIT_INFINITE) return now + kMaxWait;
  return now + std::chrono::milliseconds(
                 std::min<std::uint64_t>(
                   deadline_ms,
                   std::chrono::duration_cast<std::chrono::milliseconds>(
                     kMaxWait)
                     .count()));
}

void FillError(graph_error_info* error, const Status& status)
{
  if (!error) return;
  error->code = static_cast<std::int32_t>(status.Code());
  const auto& message = status.Message();
  const auto  length  = std::min(message.size(), sizeof(error->message) - 1);
  message.copy(error->message, length);
  error->message[length] = '\0';
}

void FillError(graph_error_info*  error,
               StatusCode         code,
               const std::string& message)
{
  FillError(error, Status::Error(code, message));
}

void ClearError(graph_error_info* error)
{
  if (error)
  {
    error->code       = GRAPH_STATUS_OK;
    error->message[0] = '\0';
  }
}

// ------------------------------------------------------ JSON <-> Parameter --

Json ParameterToJson(const ParameterValue& value)
{
  const auto& storage = value.storage();
  if (std::holds_alternative<std::nullptr_t>(storage)) return nullptr;
  if (const auto* item = std::get_if<bool>(&storage)) return *item;
  if (const auto* item = std::get_if<std::int64_t>(&storage)) return *item;
  if (const auto* item = std::get_if<double>(&storage)) return *item;
  if (const auto* item = std::get_if<std::string>(&storage)) return *item;
  if (const auto* item = std::get_if<ParameterValue::Bytes>(&storage))
    return Json{{"$bytes", *item}};
  if (const auto* items = std::get_if<graph::ParameterArray>(&storage))
  {
    Json result = Json::array();
    for (const auto& item : *items) result.push_back(ParameterToJson(item));
    return result;
  }
  Json result = Json::object();
  for (const auto& item : std::get<ParameterObject>(storage))
    result[item.first] = ParameterToJson(item.second);
  return result;
}

std::string ParameterMapToJsonText(const ParameterMap& parameters)
{
  Json result = Json::object();
  for (const auto& item : parameters)
    result[item.first] = ParameterToJson(item.second);
  return result.dump();
}

void AssignScalarParameter(ParameterMap&  target,
                           const std::string& name,
                           const Json&        value)
{
  if (value.is_boolean())
    target[name] = ParameterValue(value.get<bool>());
  else if (value.is_number_integer())
    target[name] = ParameterValue(value.get<std::int64_t>());
  else if (value.is_number_float())
    target[name] = ParameterValue(value.get<double>());
  else if (value.is_string())
    target[name] = ParameterValue(value.get<std::string>());
}

Status DecodeJsonObject(const Json&     json,
                        const char*     what,
                        ParameterMap&   out)
{
  if (!json.is_object())
    return Status::Error(StatusCode::kInvalidArgument,
                         std::string(what) + " must be a JSON object");
  for (auto iterator = json.begin(); iterator != json.end(); ++iterator)
  {
    const auto& value = iterator.value();
    if (value.is_boolean() || value.is_number_integer() ||
        value.is_number_float() || value.is_string())
      AssignScalarParameter(out, iterator.key(), value);
    else
      return Status::Error(
        StatusCode::kInvalidArgument,
        std::string(what) +
          " supports boolean, integer, number, and string values");
  }
  return Status::Ok();
}

// ----------------------------------------------------- view <-> C++ model --

StatusOr<BufferPtr> DecodeBufferView(const graph_buffer_view_v1* view)
{
  if (!view || view->struct_size != sizeof(graph_buffer_view_v1) ||
      view->abi_version != 1 || !view->type_id.data ||
      (view->stream_id.size > 0 && !view->stream_id.data) ||
      (view->trace_id.size > 0 && !view->trace_id.data) ||
      (view->metadata_json.size > 0 && !view->metadata_json.data))
    return Status::Error(StatusCode::kInvalidArgument, "invalid buffer view");
  Buffer buffer;
  buffer.type_id.assign(view->type_id.data, view->type_id.size);
  if (view->stream_id.data)
    buffer.stream_id.assign(view->stream_id.data, view->stream_id.size);
  if (view->trace_id.data)
    buffer.trace_id.assign(view->trace_id.data, view->trace_id.size);
  buffer.schema_version = view->schema_version;
  buffer.sequence       = view->sequence;
  buffer.timestamp_ns   = view->timestamp_ns;
  buffer.duration_ns    = view->duration_ns;
  try
  {
    if (view->metadata_json.data && view->metadata_json.size > 0)
    {
      const auto metadata =
        Json::parse(view->metadata_json.data,
                    view->metadata_json.data + view->metadata_json.size);
      const auto status =
        DecodeJsonObject(metadata, "buffer metadata", buffer.metadata);
      if (!status.IsOk()) return status;
    }
    if (!view->payload.data && view->payload.size > 0)
      return Status::Error(StatusCode::kInvalidArgument,
                           "buffer payload pointer is null");
    if (view->payload_type == GRAPH_PAYLOAD_UTF8)
    {
      buffer.payload =
        std::string(reinterpret_cast<const char*>(view->payload.data),
                    view->payload.size);
    }
    else if (view->payload_type == GRAPH_PAYLOAD_BYTES)
    {
      ParameterValue::Bytes bytes;
      if (view->payload.size > 0)
        bytes.assign(view->payload.data,
                     view->payload.data + view->payload.size);
      buffer.payload = std::move(bytes);
    }
    else if (view->payload_type == GRAPH_PAYLOAD_PARAMETER_JSON)
    {
      if (view->payload.size == 0)
        return Status::Error(StatusCode::kInvalidArgument,
                             "parameter JSON payload must not be empty");
      const auto parsed =
        Json::parse(view->payload.data,
                    view->payload.data + view->payload.size);
      ParameterMap decoded;
      const auto   status = DecodeJsonObject(parsed,
                                             "parameter JSON payload",
                                             decoded);
      if (!status.IsOk()) return status;
      buffer.payload = ParameterValue(std::move(decoded));
    }
    else
    {
      return Status::Error(StatusCode::kInvalidArgument,
                           "buffer payload type is invalid");
    }
  }
  catch (const std::exception& exception)
  {
    return Status::Error(StatusCode::kInvalidArgument,
                         std::string("invalid buffer view: ") +
                           exception.what());
  }
  return graph::MakeBuffer(std::move(buffer));
}

StatusOr<Event> DecodeEventView(const graph_event_view_v1* view)
{
  if (!view || view->struct_size != sizeof(graph_event_view_v1) ||
      view->abi_version != 1 ||
      (view->stream_id.size > 0 && !view->stream_id.data) ||
      (view->fields_json.size > 0 && !view->fields_json.data))
    return Status::Error(StatusCode::kInvalidArgument, "invalid event view");
  if (view->type > static_cast<std::uint32_t>(EventType::kCustom))
    return Status::Error(StatusCode::kInvalidArgument,
                         "event type is invalid");
  Event event;
  event.type = static_cast<EventType>(view->type);
  if (view->stream_id.data)
    event.stream_id.assign(view->stream_id.data, view->stream_id.size);
  event.sequence     = view->sequence;
  event.timestamp_ns = view->timestamp_ns;
  try
  {
    if (view->fields_json.data && view->fields_json.size > 0)
    {
      const auto fields =
        Json::parse(view->fields_json.data,
                    view->fields_json.data + view->fields_json.size);
      const auto status = DecodeJsonObject(fields, "event fields", event.fields);
      if (!status.IsOk()) return status;
    }
  }
  catch (const std::exception& exception)
  {
    return Status::Error(StatusCode::kInvalidArgument,
                         std::string("invalid event view: ") +
                           exception.what());
  }
  return event;
}

// -------------------------------------------------------- embed sink node --

// One frame staged by the sink for the embedder. Payload and metadata are
// copied eagerly so a later read is a plain memory handoff.
struct SinkItem
{
  std::string   type_id, stream_id, trace_id;
  std::uint32_t schema_version = 0;
  std::uint32_t payload_type   = GRAPH_PAYLOAD_BYTES;
  std::uint64_t sequence       = 0;
  std::int64_t  timestamp_ns   = 0;
  std::int64_t  duration_ns    = 0;
  std::string   metadata_json;
  std::string   payload;
};

struct SinkChannel
{
  SinkChannel(std::size_t capacity, graph::Backpressure policy)
    : queue(capacity, policy)
  {}

  graph::Queue             queue;
  graph::CancellationToken token;
};

struct RuntimeState;
struct WorkflowHandle;

// Terminal node that hands processed buffers to the embedding host. Buffers
// are staged into a bounded queue with the framework's backpressure policies
// (a full queue under kBlock blocks the run loop and propagates back
// pressure upstream). EOS closes the staging queue after the last frame, so
// readers drain the remaining frames and then see end-of-stream.
class EmbedSink final : public graph::Node
{
public:
  explicit EmbedSink(RuntimeState* runtime)
    : runtime_(runtime)
  {}

  ~EmbedSink() override;

  graph::Status Configure(const graph::ParameterMap& parameters) override
  {
    const auto capacity = parameters.find("queue_capacity");
    if (capacity != parameters.end())
    {
      const auto* parsed = capacity->second.GetIf<std::int64_t>();
      if (!parsed || *parsed <= 0)
        return Status::Error(StatusCode::kInvalidArgument,
                             "queue_capacity must be a positive integer");
      capacity_ = static_cast<std::size_t>(*parsed);
    }
    const auto policy = parameters.find("backpressure");
    if (policy != parameters.end())
    {
      const auto* parsed = policy->second.GetIf<std::string>();
      if (!parsed)
        return Status::Error(StatusCode::kInvalidArgument,
                             "backpressure must be a string");
      if (*parsed == "block") policy_ = graph::Backpressure::kBlock;
      else if (*parsed == "drop_newest")
        policy_ = graph::Backpressure::kDropNewest;
      else if (*parsed == "drop_oldest")
        policy_ = graph::Backpressure::kDropOldest;
      else if (*parsed == "latest") policy_ = graph::Backpressure::kLatest;
      else if (*parsed == "fail") policy_ = graph::Backpressure::kFail;
      else
        return Status::Error(
          StatusCode::kInvalidArgument,
          "backpressure must be one of block, drop_newest, drop_oldest, "
          "latest, fail");
    }
    return Status::Ok();
  }

  graph::Status Prepare(graph::NodeContext& context) override;

  graph::Status HandleData(graph::PortId,
                           const BufferPtr&    buffer,
                           graph::NodeContext&,
                           graph::OutputEmitter&) override
  {
    if (!channel_)
      return Status::Error(StatusCode::kFailedPrecondition,
                           "embed sink is not prepared");
    if (!buffer)
      return Status::Error(StatusCode::kInvalidArgument,
                           "embed sink received a null buffer");
    auto item = EncodeSinkItem(*buffer);
    if (!item.ok()) return item.status();

    graph::QueueItem queue_item;
    Buffer           carrier;
    carrier.type_id = "graph.embed.sink.frame";
    carrier.payload = std::move(item).value();
    queue_item.payload = graph::MakeBuffer(std::move(carrier));
    const auto result  = channel_->queue.Push(
      std::move(queue_item),
      std::chrono::steady_clock::now() + std::chrono::seconds(5),
      channel_->token);
    // Dropped frames are a policy decision (drop_newest/drop_oldest/latest),
    // not a failure.
    if (result.disposition == graph::PushDisposition::kAccepted ||
        result.disposition == graph::PushDisposition::kDropped)
      return Status::Ok();
    return result.status;
  }

  graph::Status HandleEvent(graph::PortId,
                            const Event& event,
                            graph::NodeContext&,
                            graph::OutputEmitter&) override
  {
    if (event.type == EventType::kEos && channel_)
      channel_->queue.Close(Status::Ok());
    return Status::Ok();
  }

  graph::Status Stop(graph::StopReason, graph::NodeContext&) override
  {
    if (channel_)
    {
      channel_->token.Cancel();
      channel_->queue.Close(
        Status::Error(StatusCode::kCancelled, "workflow stopped"));
    }
    return Status::Ok();
  }

private:
  static StatusOr<SinkItem> EncodeSinkItem(const Buffer& buffer)
  {
    SinkItem item;
    item.type_id        = buffer.type_id;
    item.stream_id      = buffer.stream_id;
    item.trace_id       = buffer.trace_id;
    item.schema_version = buffer.schema_version;
    item.sequence       = buffer.sequence;
    item.timestamp_ns   = buffer.timestamp_ns;
    item.duration_ns    = buffer.duration_ns;
    try
    {
      item.metadata_json = ParameterMapToJsonText(buffer.metadata);
    }
    catch (const std::exception& exception)
    {
      return Status::Error(StatusCode::kInvalidArgument,
                           std::string("buffer metadata is not JSON: ") +
                             exception.what());
    }
    if (const auto* text = std::any_cast<std::string>(&buffer.payload))
    {
      item.payload_type = GRAPH_PAYLOAD_UTF8;
      item.payload      = *text;
    }
    else if (const auto* bytes =
               std::any_cast<ParameterValue::Bytes>(&buffer.payload))
    {
      item.payload_type = GRAPH_PAYLOAD_BYTES;
      item.payload.assign(bytes->begin(), bytes->end());
    }
    else if (const auto* parameter =
               std::any_cast<ParameterValue>(&buffer.payload))
    {
      item.payload_type = GRAPH_PAYLOAD_PARAMETER_JSON;
      try
      {
        item.payload = ParameterToJson(*parameter).dump();
      }
      catch (const std::exception& exception)
      {
        return Status::Error(StatusCode::kInvalidArgument,
                             std::string("buffer payload is not JSON: ") +
                               exception.what());
      }
    }
    else
    {
      return Status::Error(
        StatusCode::kInvalidArgument,
        "embed sink supports string, bytes, or ParameterValue payloads");
    }
    return item;
  }

  void Unregister();

  RuntimeState* runtime_ = nullptr;
  std::string   key_;
  std::size_t   capacity_            = 64;
  graph::Backpressure policy_        = graph::Backpressure::kBlock;
  std::shared_ptr<SinkChannel> channel_;
};

// ---------------------------------------------------------------- runtime --

struct RuntimeState
{
  RuntimeState()
    : registry(std::make_shared<graph::NodeRegistry>())
    , bus(std::make_shared<graph::MessageBus>())
    , controller(*registry, *bus)
  {}

  ~RuntimeState()
  {
    // Release subscriptions before the bus they point into.
    for (auto& subscription : subscriptions) subscription.Reset();
  }

  std::weak_ptr<SinkChannel>* FindSink(const std::string& workflow_id,
                                       const std::string& node_id)
  {
    std::lock_guard<std::mutex> lock(sink_mutex);
    const auto                  iterator =
      sink_channels.find(workflow_id + "/" + node_id);
    return iterator == sink_channels.end() ? nullptr : &iterator->second;
  }

  std::shared_ptr<graph::NodeRegistry> registry;
  std::shared_ptr<graph::MessageBus>   bus;
  graph::GraphController               controller;

  std::mutex                                        sink_mutex;
  std::map<std::string, std::weak_ptr<SinkChannel>> sink_channels;

  // Out-of-band observability: the built-in topics land in a bounded ring
  // that hosts poll; overflow drops the oldest record. closing is set under
  // ring_mutex before the state is destroyed so in-flight polls unwind
  // instead of touching freed memory.
  std::mutex                       ring_mutex;
  std::condition_variable          ring_changed;
  std::deque<Message>              ring;
  bool                             closing = false;
  std::vector<graph::Subscription> subscriptions;

  std::set<WorkflowHandle*> workflows;
  std::mutex                workflow_mutex;
};

Status EmbedSink::Prepare(graph::NodeContext& context)
{
  key_     = context.workflow_id() + "/" + context.node_id();
  channel_ = std::make_shared<SinkChannel>(capacity_, policy_);
  std::lock_guard<std::mutex> lock(runtime_->sink_mutex);
  runtime_->sink_channels[key_] = channel_;
  return Status::Ok();
}

void EmbedSink::Unregister()
{
  if (key_.empty() || !runtime_) return;
  std::lock_guard<std::mutex> lock(runtime_->sink_mutex);
  const auto iterator = runtime_->sink_channels.find(key_);
  if (iterator != runtime_->sink_channels.end() &&
      iterator->second.lock() == channel_)
    runtime_->sink_channels.erase(iterator);
}

EmbedSink::~EmbedSink() { Unregister(); }

struct WorkflowHandle
{
  std::shared_ptr<graph::WorkflowInstance> instance;
  RuntimeState*                            runtime = nullptr;
  std::string                              workflow_id;
};

Status RegisterSinkType(graph::NodeRegistry& registry, RuntimeState* runtime)
{
  graph::NodeDescriptor descriptor;
  descriptor.type_name       = "graph.embed.sink";
  descriptor.description     = "Hands processed buffers to the embedding host";
  descriptor.supported_modes = {graph::ExecutionMode::kStreaming};
  descriptor.inputs.push_back({"in", true, graph::Caps{}});
  descriptor.outputs.push_back({"out", graph::Caps{}});
  descriptor.parameters.push_back(
    {"queue_capacity",
     ParameterKind::kInteger,
     false,
     static_cast<std::int64_t>(64),
     "Capacity of the staging queue handed to the host"});
  descriptor.parameters.push_back(
    {"backpressure",
     ParameterKind::kString,
     false,
     std::string("block"),
     "Full-queue policy: block, drop_newest, drop_oldest, latest, or fail"});
  return registry.Register(std::move(descriptor), [runtime] {
    return std::unique_ptr<graph::Node>(std::make_unique<EmbedSink>(runtime));
  });
}

// Single contiguous allocation: [struct][strings...]. Views point into the
// tail; one release call frees everything.
graph_output_frame* MakeOutputFrame(const SinkItem& item)
{
  const auto total = sizeof(graph_output_frame) + item.type_id.size() +
                     item.stream_id.size() + item.trace_id.size() +
                     item.metadata_json.size() + item.payload.size();
  auto* memory = static_cast<std::byte*>(std::malloc(total));
  if (!memory) return nullptr;
  auto* frame  = new (memory) graph_output_frame{};
  auto* cursor = memory + sizeof(graph_output_frame);
  const auto place = [&cursor](const std::string& source, void* view,
                               bool is_blob) {
    if (!source.empty()) std::memcpy(cursor, source.data(), source.size());
    if (is_blob)
    {
      static_cast<graph_blob_view*>(view)->data =
        reinterpret_cast<const std::uint8_t*>(cursor);
      static_cast<graph_blob_view*>(view)->size = source.size();
    }
    else
    {
      static_cast<graph_string_view*>(view)->data =
        reinterpret_cast<const char*>(cursor);
      static_cast<graph_string_view*>(view)->size = source.size();
    }
    cursor += source.size();
  };
  place(item.type_id, &frame->type_id, false);
  place(item.stream_id, &frame->stream_id, false);
  place(item.trace_id, &frame->trace_id, false);
  place(item.metadata_json, &frame->metadata_json, true);
  place(item.payload, &frame->payload, true);
  frame->schema_version = item.schema_version;
  frame->payload_type   = item.payload_type;
  frame->sequence       = item.sequence;
  frame->timestamp_ns   = item.timestamp_ns;
  frame->duration_ns    = item.duration_ns;
  return frame;
}

graph_bus_message* MakeBusMessage(const Message& message)
{
  std::string attributes_json;
  try
  {
    attributes_json = ParameterMapToJsonText(message.attributes);
  }
  catch (const std::exception&)
  {
    attributes_json.clear();
  }
  const std::string& status_message = message.status.Message();
  const auto         total          = sizeof(graph_bus_message) +
                      message.topic.size() + message.graph_id.size() +
                      message.node_id.size() + message.trace_id.size() +
                      status_message.size() + attributes_json.size();
  auto* memory = static_cast<std::byte*>(std::malloc(total));
  if (!memory) return nullptr;
  auto* record = new (memory) graph_bus_message{};
  auto* cursor = memory + sizeof(graph_bus_message);
  const auto place = [&cursor](const std::string& source,
                               graph_string_view* view) {
    if (!source.empty()) std::memcpy(cursor, source.data(), source.size());
    view->data = reinterpret_cast<const char*>(cursor);
    view->size = source.size();
    cursor += source.size();
  };
  place(message.topic, &record->topic);
  place(message.graph_id, &record->graph_id);
  place(message.node_id, &record->node_id);
  place(message.trace_id, &record->trace_id);
  place(status_message, &record->status_message);
  if (!attributes_json.empty())
    std::memcpy(cursor, attributes_json.data(), attributes_json.size());
  record->attributes_json.data =
    reinterpret_cast<const std::uint8_t*>(cursor);
  record->attributes_json.size = attributes_json.size();
  cursor += attributes_json.size();
  record->status_code = static_cast<std::int32_t>(message.status.Code());
  return record;
}

Status PushResultStatus(const graph::PushResult& result)
{
  if (result.disposition == graph::PushDisposition::kAccepted ||
      result.disposition == graph::PushDisposition::kDropped)
    return Status::Ok();
  return result.status;
}

}   // namespace

// ------------------------------------------------------------------- C API --

extern "C" {

void graph_output_frame_release(graph_output_frame* frame)
{
  if (frame) std::free(frame);
}

void graph_bus_message_release(graph_bus_message* message)
{
  if (message) std::free(message);
}

graph_runtime* graph_runtime_create(void)
{
  auto* runtime = new (std::nothrow) RuntimeState();
  if (!runtime) return nullptr;
  if (!RegisterSinkType(*runtime->registry, runtime).IsOk())
  {
    delete runtime;
    return nullptr;
  }
  const auto watch = [runtime](const char* topic) {
    auto subscription =
      runtime->bus->Subscribe(topic, graph::SubscriptionOptions{},
                              [runtime](const Message& message) {
                                std::lock_guard<std::mutex> lock(
                                  runtime->ring_mutex);
                                if (runtime->ring.size() >= 1024)
                                  runtime->ring.pop_front();
                                runtime->ring.push_back(message);
                                runtime->ring_changed.notify_all();
                              });
    if (subscription.ok())
      runtime->subscriptions.push_back(std::move(subscription).value());
  };
  watch("workflow/state");
  watch("node/state");
  watch("node/error");
  return reinterpret_cast<graph_runtime*>(runtime);
}

void graph_runtime_destroy(graph_runtime* runtime)
{
  if (!runtime) return;
  auto* state = reinterpret_cast<RuntimeState*>(runtime);
  // Wake polls blocked on the ring and wait for in-flight ones to leave;
  // after the flag is set under ring_mutex no poll touches the ring again.
  {
    std::lock_guard<std::mutex> lock(state->ring_mutex);
    state->closing = true;
    state->ring_changed.notify_all();
  }
  // Let queued bus messages drain into the ring before unsubscribing.
  state->bus->Drain(std::chrono::steady_clock::now() +
                    std::chrono::seconds(1));
  // Workflow instances hold non-owning references into this state; stop and
  // release every workflow before tearing the state down.
  std::set<WorkflowHandle*> workflows;
  {
    std::lock_guard<std::mutex> lock(state->workflow_mutex);
    workflows = state->workflows;
    state->workflows.clear();
  }
  for (auto* workflow : workflows)
    graph_workflow_destroy(reinterpret_cast<graph_workflow*>(workflow));
  delete state;
}

graph_status_code graph_runtime_load_json(graph_runtime*    runtime,
                                          const char*       json_text,
                                          std::uint64_t     json_size,
                                          graph_workflow**  out_workflow,
                                          graph_error_info* error)
{
  ClearError(error);
  auto* state = reinterpret_cast<RuntimeState*>(runtime);
  if (!state || !json_text || json_size == 0 || !out_workflow)
  {
    FillError(error, StatusCode::kInvalidArgument, "invalid arguments");
    return GRAPH_STATUS_INVALID_ARGUMENT;
  }
  graph::GraphLoader loader;
  auto               spec = loader.LoadJson(std::string(json_text, json_size));
  if (!spec.ok())
  {
    FillError(error, spec.status());
    return static_cast<graph_status_code>(spec.status().Code());
  }
  auto workflow_result = state->controller.Create(std::move(spec).value());
  if (!workflow_result.ok())
  {
    FillError(error, workflow_result.status());
    return static_cast<graph_status_code>(workflow_result.status().Code());
  }
  auto* handle        = new WorkflowHandle();
  handle->instance    = std::move(workflow_result).value();
  handle->runtime     = state;
  handle->workflow_id = handle->instance->spec().workflow_id;
  {
    std::lock_guard<std::mutex> lock(state->workflow_mutex);
    state->workflows.insert(handle);
  }
  *out_workflow = reinterpret_cast<graph_workflow*>(handle);
  return GRAPH_STATUS_OK;
}

graph_status_code graph_runtime_load_json_file(graph_runtime*    runtime,
                                               const char*       path,
                                               graph_workflow**  out_workflow,
                                               graph_error_info* error)
{
  ClearError(error);
  auto* state = reinterpret_cast<RuntimeState*>(runtime);
  if (!state || !path || !out_workflow)
  {
    FillError(error, StatusCode::kInvalidArgument, "invalid arguments");
    return GRAPH_STATUS_INVALID_ARGUMENT;
  }
  graph::GraphLoader loader;
  auto               spec = loader.LoadJsonFile(path);
  if (!spec.ok())
  {
    FillError(error, spec.status());
    return static_cast<graph_status_code>(spec.status().Code());
  }
  auto workflow_result = state->controller.Create(std::move(spec).value());
  if (!workflow_result.ok())
  {
    FillError(error, workflow_result.status());
    return static_cast<graph_status_code>(workflow_result.status().Code());
  }
  auto* handle        = new WorkflowHandle();
  handle->instance    = std::move(workflow_result).value();
  handle->runtime     = state;
  handle->workflow_id = handle->instance->spec().workflow_id;
  {
    std::lock_guard<std::mutex> lock(state->workflow_mutex);
    state->workflows.insert(handle);
  }
  *out_workflow = reinterpret_cast<graph_workflow*>(handle);
  return GRAPH_STATUS_OK;
}

graph_status_code graph_workflow_start(graph_workflow*   workflow,
                                       graph_error_info* error)
{
  ClearError(error);
  auto* handle = reinterpret_cast<WorkflowHandle*>(workflow);
  if (!handle)
  {
    FillError(error, StatusCode::kInvalidArgument, "null workflow");
    return GRAPH_STATUS_INVALID_ARGUMENT;
  }
  const auto status = handle->instance->Start();
  if (!status.IsOk())
  {
    FillError(error, status);
    return static_cast<graph_status_code>(status.Code());
  }
  return GRAPH_STATUS_OK;
}

graph_status_code graph_workflow_pause(graph_workflow*   workflow,
                                       std::uint32_t     pause_mode,
                                       graph_error_info* error)
{
  ClearError(error);
  auto* handle = reinterpret_cast<WorkflowHandle*>(workflow);
  if (!handle ||
      pause_mode >
        static_cast<std::uint32_t>(graph::PauseMode::kSafeHold))
  {
    FillError(error, StatusCode::kInvalidArgument, "invalid arguments");
    return GRAPH_STATUS_INVALID_ARGUMENT;
  }
  const auto status =
    handle->instance->Pause(static_cast<graph::PauseMode>(pause_mode));
  if (!status.IsOk())
  {
    FillError(error, status);
    return static_cast<graph_status_code>(status.Code());
  }
  return GRAPH_STATUS_OK;
}

graph_status_code graph_workflow_resume(graph_workflow*   workflow,
                                        graph_error_info* error)
{
  ClearError(error);
  auto* handle = reinterpret_cast<WorkflowHandle*>(workflow);
  if (!handle)
  {
    FillError(error, StatusCode::kInvalidArgument, "null workflow");
    return GRAPH_STATUS_INVALID_ARGUMENT;
  }
  const auto status = handle->instance->Resume();
  if (!status.IsOk())
  {
    FillError(error, status);
    return static_cast<graph_status_code>(status.Code());
  }
  return GRAPH_STATUS_OK;
}

graph_status_code graph_workflow_stop(graph_workflow*   workflow,
                                      std::uint32_t     stop_reason,
                                      graph_error_info* error)
{
  ClearError(error);
  auto* handle = reinterpret_cast<WorkflowHandle*>(workflow);
  if (!handle || stop_reason > GRAPH_STOP_SHUTDOWN)
  {
    FillError(error, StatusCode::kInvalidArgument, "invalid arguments");
    return GRAPH_STATUS_INVALID_ARGUMENT;
  }
  const auto status =
    handle->instance->Stop(static_cast<graph::StopReason>(stop_reason));
  if (!status.IsOk())
  {
    FillError(error, status);
    return static_cast<graph_status_code>(status.Code());
  }
  return GRAPH_STATUS_OK;
}

graph_status_code graph_workflow_signal(graph_workflow*   workflow,
                                        const char*       signal_name,
                                        graph_error_info* error)
{
  ClearError(error);
  auto* handle = reinterpret_cast<WorkflowHandle*>(workflow);
  if (!handle || !signal_name)
  {
    FillError(error, StatusCode::kInvalidArgument, "invalid arguments");
    return GRAPH_STATUS_INVALID_ARGUMENT;
  }
  const auto status = handle->instance->Signal(signal_name);
  if (!status.IsOk())
  {
    FillError(error, status);
    return static_cast<graph_status_code>(status.Code());
  }
  return GRAPH_STATUS_OK;
}

graph_status_code graph_workflow_state(graph_workflow* workflow,
                                       std::int32_t*   out_state)
{
  auto* handle = reinterpret_cast<WorkflowHandle*>(workflow);
  if (!handle || !out_state) return GRAPH_STATUS_INVALID_ARGUMENT;
  *out_state = static_cast<std::int32_t>(handle->instance->state());
  return GRAPH_STATUS_OK;
}

graph_status_code graph_workflow_wait(graph_workflow*   workflow,
                                      std::uint64_t     deadline_ms,
                                      std::int32_t*     out_state,
                                      graph_error_info* error)
{
  ClearError(error);
  auto* handle = reinterpret_cast<WorkflowHandle*>(workflow);
  if (!handle || !out_state)
  {
    FillError(error, StatusCode::kInvalidArgument, "invalid arguments");
    return GRAPH_STATUS_INVALID_ARGUMENT;
  }
  *out_state       = static_cast<std::int32_t>(handle->instance->state());
  const auto status = handle->instance->Wait(DeadlineAfterMs(deadline_ms));
  *out_state       = static_cast<std::int32_t>(handle->instance->state());
  if (!status.IsOk())
  {
    FillError(error, status);
    return static_cast<graph_status_code>(status.Code());
  }
  return GRAPH_STATUS_OK;
}

void graph_workflow_destroy(graph_workflow* workflow)
{
  auto* handle = reinterpret_cast<WorkflowHandle*>(workflow);
  if (!handle) return;
  if (handle->runtime)
  {
    std::lock_guard<std::mutex> lock(handle->runtime->workflow_mutex);
    handle->runtime->workflows.erase(handle);
  }
  // The instance destructor stops the workflow (kShutdown) and joins its
  // tasks; sink nodes unregister their channels while doing so.
  handle->instance.reset();
  delete handle;
}

graph_status_code graph_workflow_push_buffer(
  graph_workflow*             workflow,
  const char*                 node_id,
  const char*                 input_port,
  const graph_buffer_view_v1* buffer,
  std::uint64_t               deadline_ms,
  graph_error_info*           error)
{
  ClearError(error);
  auto* handle = reinterpret_cast<WorkflowHandle*>(workflow);
  if (!handle || !node_id || !input_port || !buffer)
  {
    FillError(error, StatusCode::kInvalidArgument, "invalid arguments");
    return GRAPH_STATUS_INVALID_ARGUMENT;
  }
  auto decoded = DecodeBufferView(buffer);
  if (!decoded.ok())
  {
    FillError(error, decoded.status());
    return static_cast<graph_status_code>(decoded.status().Code());
  }
  const auto result =
    handle->instance->PushBuffer(node_id,
                                 input_port,
                                 std::move(decoded).value(),
                                 DeadlineAfterMs(deadline_ms));
  const auto status = PushResultStatus(result);
  if (!status.IsOk())
  {
    FillError(error, status);
    return static_cast<graph_status_code>(status.Code());
  }
  return GRAPH_STATUS_OK;
}

graph_status_code graph_workflow_send_event(
  graph_workflow*            workflow,
  const char*                node_id,
  const char*                input_port,
  const graph_event_view_v1* event,
  std::uint64_t              deadline_ms,
  graph_error_info*          error)
{
  ClearError(error);
  auto* handle = reinterpret_cast<WorkflowHandle*>(workflow);
  if (!handle || !node_id || !input_port || !event)
  {
    FillError(error, StatusCode::kInvalidArgument, "invalid arguments");
    return GRAPH_STATUS_INVALID_ARGUMENT;
  }
  auto decoded = DecodeEventView(event);
  if (!decoded.ok())
  {
    FillError(error, decoded.status());
    return static_cast<graph_status_code>(decoded.status().Code());
  }
  const auto result =
    handle->instance->SendEvent(node_id,
                                input_port,
                                std::move(decoded).value(),
                                DeadlineAfterMs(deadline_ms));
  const auto status = PushResultStatus(result);
  if (!status.IsOk())
  {
    FillError(error, status);
    return static_cast<graph_status_code>(status.Code());
  }
  return GRAPH_STATUS_OK;
}

graph_status_code graph_workflow_read_output(
  graph_workflow*      workflow,
  const char*          sink_node_id,
  std::uint64_t        deadline_ms,
  graph_output_frame** out_frame,
  graph_error_info*    error)
{
  ClearError(error);
  auto* handle = reinterpret_cast<WorkflowHandle*>(workflow);
  if (!handle || !sink_node_id || !out_frame)
  {
    FillError(error, StatusCode::kInvalidArgument, "invalid arguments");
    return GRAPH_STATUS_INVALID_ARGUMENT;
  }
  const auto channel_ref =
    handle->runtime->FindSink(handle->workflow_id, sink_node_id);
  if (!channel_ref)
  {
    FillError(error, StatusCode::kNotFound,
              "sink node is not registered; is the workflow started?");
    return GRAPH_STATUS_NOT_FOUND;
  }
  auto channel = channel_ref->lock();
  if (!channel)
  {
    FillError(error, StatusCode::kNotFound, "sink node is not registered");
    return GRAPH_STATUS_NOT_FOUND;
  }
  auto item = channel->queue.Read(DeadlineAfterMs(deadline_ms),
                                  channel->token);
  if (!item.ok())
  {
    FillError(error, item.status());
    return static_cast<graph_status_code>(item.status().Code());
  }
  const auto* buffer = std::get_if<BufferPtr>(&item->payload);
  if (!buffer || !*buffer)
  {
    FillError(error, StatusCode::kInternal, "sink queued an invalid item");
    return GRAPH_STATUS_INTERNAL;
  }
  const auto* sink_item = std::any_cast<SinkItem>(&(*buffer)->payload);
  if (!sink_item)
  {
    FillError(error, StatusCode::kInternal, "sink queued an invalid frame");
    return GRAPH_STATUS_INTERNAL;
  }
  auto* frame = MakeOutputFrame(*sink_item);
  if (!frame)
  {
    FillError(error, StatusCode::kResourceExhausted, "out of memory");
    return GRAPH_STATUS_RESOURCE_EXHAUSTED;
  }
  *out_frame = frame;
  return GRAPH_STATUS_OK;
}

graph_status_code graph_runtime_poll_message(graph_runtime*      runtime,
                                             std::uint64_t       deadline_ms,
                                             graph_bus_message** out_message,
                                             graph_error_info*   error)
{
  ClearError(error);
  auto* state = reinterpret_cast<RuntimeState*>(runtime);
  if (!state || !out_message)
  {
    FillError(error, StatusCode::kInvalidArgument, "invalid arguments");
    return GRAPH_STATUS_INVALID_ARGUMENT;
  }
  std::unique_lock<std::mutex> lock(state->ring_mutex);
  if (state->ring.empty() && !state->closing)
  {
    const auto deadline = DeadlineAfterMs(deadline_ms);
    state->ring_changed.wait_until(lock, deadline, [state] {
      return !state->ring.empty() || state->closing;
    });
  }
  if (state->ring.empty())
  {
    if (state->closing)
      FillError(error, StatusCode::kClosed, "runtime is closing");
    else
      FillError(error, StatusCode::kDeadlineExceeded, "no bus message");
    return state->closing ? GRAPH_STATUS_CLOSED
                          : GRAPH_STATUS_DEADLINE_EXCEEDED;
  }
  auto* record = MakeBusMessage(state->ring.front());
  state->ring.pop_front();
  lock.unlock();
  if (!record)
  {
    FillError(error, StatusCode::kResourceExhausted, "out of memory");
    return GRAPH_STATUS_RESOURCE_EXHAUSTED;
  }
  *out_message = record;
  return GRAPH_STATUS_OK;
}

}   // extern "C"
