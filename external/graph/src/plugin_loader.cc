#include "graph/plugin/plugin_loader.h"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <dlfcn.h>
#include <exception>
#include <iostream>
#include <mutex>
#include <nlohmann/json.hpp>
#include <limits>
#include <cstddef>

namespace {
using Json = nlohmann::json;

Json ParameterToJson(const graph::ParameterValue& value)
{
  const auto& storage = value.storage();
  if (std::holds_alternative<std::nullptr_t>(storage)) return nullptr;
  if (const auto* item = std::get_if<bool>(&storage)) return *item;
  if (const auto* item = std::get_if<std::int64_t>(&storage)) return *item;
  if (const auto* item = std::get_if<double>(&storage)) return *item;
  if (const auto* item = std::get_if<std::string>(&storage)) return *item;
  if (const auto* item = std::get_if<graph::ParameterValue::Bytes>(&storage))
    return Json{{"$bytes", *item}};
  if (const auto* items = std::get_if<graph::ParameterArray>(&storage)) {
    Json result = Json::array();
    for (const auto& item : *items) result.push_back(ParameterToJson(item));
    return result;
  }
  Json result = Json::object();
  for (const auto& item : std::get<graph::ParameterObject>(storage))
    result[item.first] = ParameterToJson(item.second);
  return result;
}

graph::ParameterValue ParameterFromJson(const Json& value)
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
    graph::ParameterArray result;
    for (const auto& item : value) result.emplace_back(ParameterFromJson(item));
    return result;
  }
  if (value.size() == 1 && value.contains("$bytes"))
    return value.at("$bytes").get<graph::ParameterValue::Bytes>();
  graph::ParameterObject result;
  for (auto iterator = value.begin(); iterator != value.end(); ++iterator)
    result.emplace(iterator.key(), ParameterFromJson(iterator.value()));
  return result;
}

Json ParameterMapToJson(const graph::ParameterMap& parameters)
{
  Json result = Json::object();
  for (const auto& item : parameters)
    result[item.first] = ParameterToJson(item.second);
  return result;
}

graph::Status StatusFromCode(graph_status_code  code,
                             const std::string& operation)
{
  if (code == GRAPH_STATUS_OK) return graph::Status::Ok();
  if (code < GRAPH_STATUS_INVALID_ARGUMENT || code > GRAPH_STATUS_CLOSED)
    return graph::Status::Error(
      graph::StatusCode::kPluginError,
      "plugin returned invalid status from " + operation);
  return graph::Status::Error(static_cast<graph::StatusCode>(code),
                              "plugin " + operation + " failed");
}

graph_node_context_v1 MakeContext(graph::NodeContext& context)
{
  graph_node_context_v1 result{};
  result.struct_size = sizeof(result);
  result.abi_version = 1;
  result.workflow_id = {context.workflow_id().data(),
                        context.workflow_id().size()};
  result.node_id     = {context.node_id().data(), context.node_id().size()};
  result.cancelled =
    context.cancellation() && context.cancellation()->IsCancelled();
  result.cancellation_context = &context;
  result.is_cancelled = [](void* p) -> std::uint32_t {
    auto* c = static_cast<graph::NodeContext*>(p);
    return c->cancellation() && c->cancellation()->IsCancelled();
  };
  result.services_context = &context;
  result.resolve_service = [](void* p, graph_string_view name,
                              std::uint32_t version) -> const void* {
    if (!p || !name.data || name.size == 0) return nullptr;
    return static_cast<graph::NodeContext*>(p)->ResolveService(
      std::string_view(name.data, name.size), version);
  };
  return result;
}

graph::StatusOr<graph::BufferPtr> DecodeAbiBuffer(
  const graph_buffer_view_v1* view)
{
  if (!view || view->struct_size != sizeof(graph_buffer_view_v1) ||
      view->abi_version != 1 || !view->type_id.data ||
      (view->stream_id.size > 0 && !view->stream_id.data) ||
      (view->trace_id.size > 0 && !view->trace_id.data) ||
      (view->metadata_json.size > 0 && !view->metadata_json.data))
    return graph::Status::Error(graph::StatusCode::kInvalidArgument,
                                "plugin emitted an invalid buffer view");
  graph::Buffer buffer;
  buffer.type_id.assign(view->type_id.data, view->type_id.size);
  if (view->stream_id.data)
    buffer.stream_id.assign(view->stream_id.data, view->stream_id.size);
  if (view->trace_id.data)
    buffer.trace_id.assign(view->trace_id.data, view->trace_id.size);
  buffer.schema_version = view->schema_version;
  buffer.sequence       = view->sequence;
  buffer.timestamp_ns   = view->timestamp_ns;
  buffer.duration_ns    = view->duration_ns;
  try {
    if (view->metadata_json.data && view->metadata_json.size > 0) {
      const auto metadata = ParameterFromJson(
        Json::parse(view->metadata_json.data,
                    view->metadata_json.data + view->metadata_json.size));
      const auto* object = metadata.GetIf<graph::ParameterObject>();
      if (!object)
        return graph::Status::Error(graph::StatusCode::kInvalidArgument,
                                    "buffer metadata must be a JSON object");
      buffer.metadata = *object;
    }
    if (!view->payload.data && view->payload.size > 0)
      return graph::Status::Error(graph::StatusCode::kInvalidArgument,
                                  "buffer payload pointer is null");
    if (view->payload_type == GRAPH_PAYLOAD_UTF8) {
      if (view->payload.size == 0)
        buffer.payload = std::string();
      else
        buffer.payload = std::string(
          reinterpret_cast<const char*>(view->payload.data), view->payload.size);
    }
    else if (view->payload_type == GRAPH_PAYLOAD_BYTES) {
      graph::ParameterValue::Bytes bytes;
      if (view->payload.size > 0)
        bytes.assign(view->payload.data,
                     view->payload.data + view->payload.size);
      buffer.payload = std::move(bytes);
    }
    else if (view->payload_type == GRAPH_PAYLOAD_PARAMETER_JSON) {
      if (view->payload.size == 0)
        return graph::Status::Error(graph::StatusCode::kInvalidArgument,
                                    "parameter JSON payload must not be empty");
      buffer.payload = ParameterFromJson(Json::parse(
        view->payload.data, view->payload.data + view->payload.size));
    }
    else {
      return graph::Status::Error(graph::StatusCode::kInvalidArgument,
                                  "buffer payload type is invalid");
    }
  }
  catch (const std::exception& exception) {
    return graph::Status::Error(
      graph::StatusCode::kInvalidArgument,
      std::string("invalid ABI buffer: ") + exception.what());
  }
  return graph::MakeBuffer(std::move(buffer));
}

graph::StatusOr<graph::Event> DecodeAbiEvent(const graph_event_view_v1* view)
{
  if (!view || view->struct_size != sizeof(graph_event_view_v1) ||
      view->abi_version != 1 ||
      (view->stream_id.size > 0 && !view->stream_id.data) ||
      (view->fields_json.size > 0 && !view->fields_json.data))
    return graph::Status::Error(graph::StatusCode::kInvalidArgument,
                                "plugin emitted an invalid event view");
  graph::Event event;
  event.type = static_cast<graph::EventType>(view->type);
  if (view->stream_id.data)
    event.stream_id.assign(view->stream_id.data, view->stream_id.size);
  event.sequence     = view->sequence;
  event.timestamp_ns = view->timestamp_ns;
  try {
    if (view->fields_json.data && view->fields_json.size > 0) {
      const auto fields = ParameterFromJson(
        Json::parse(view->fields_json.data,
                    view->fields_json.data + view->fields_json.size));
      const auto* object = fields.GetIf<graph::ParameterObject>();
      if (!object)
        return graph::Status::Error(graph::StatusCode::kInvalidArgument,
                                    "event fields must be a JSON object");
      event.fields = *object;
    }
  }
  catch (const std::exception& exception) {
    return graph::Status::Error(
      graph::StatusCode::kInvalidArgument,
      std::string("invalid ABI event: ") + exception.what());
  }
  const auto validation = graph::ValidateEvent(event);
  if (!validation.IsOk()) return validation;
  return event;
}

class AbiNode final : public graph::Node
{
public:
  AbiNode(const graph_node_vtable_v1* table, void* plugin_context)
    : table_(table)
    , plugin_context_(plugin_context)
  {}

  ~AbiNode() override
  {
    if (instance_ && table_->destroy)
      table_->destroy(plugin_context_, instance_);
  }

  graph::Status Configure(const graph::ParameterMap& parameters) override
  {
    const auto configuration = ParameterMapToJson(parameters).dump();
    auto       status        = Create(configuration);
    if (!status.IsOk()) return status;
    const graph_blob_view blob{
      reinterpret_cast<const std::uint8_t*>(configuration.data()),
      configuration.size()};
    return CallbackResult(
      table_->configure ? table_->configure(plugin_context_, instance_, blob)
                        : GRAPH_STATUS_OK,
      "configure");
  }

  graph::Status Prepare(graph::NodeContext& context) override
  {
    const auto abi_context = MakeContext(context);
    return CallbackResult(
      table_->prepare
        ? table_->prepare(plugin_context_, instance_, &abi_context)
        : GRAPH_STATUS_OK,
      "prepare");
  }

  graph::Status Start(graph::NodeContext& context) override
  {
    const auto abi_context = MakeContext(context);
    return CallbackResult(
      table_->start ? table_->start(plugin_context_, instance_, &abi_context)
                    : GRAPH_STATUS_OK,
      "start");
  }

  graph::Status HandleData(graph::PortId           input_port_id,
                           const graph::BufferPtr& buffer,
                           graph::NodeContext&     context,
                           graph::OutputEmitter&   outputs) override
  {
    if (!buffer)
      return graph::Status::Error(graph::StatusCode::kInvalidArgument,
                                  "cannot pass a null buffer to a plugin");
    const std::string metadata = ParameterMapToJson(buffer->metadata).dump();
    std::string       encoded_payload;
    graph_blob_view   payload{};
    std::uint32_t     payload_type = GRAPH_PAYLOAD_BYTES;
    if (const auto* text = std::any_cast<std::string>(&buffer->payload)) {
      payload_type = GRAPH_PAYLOAD_UTF8;
      payload      = {reinterpret_cast<const std::uint8_t*>(text->data()),
                      text->size()};
    }
    else if (const auto* bytes =
               std::any_cast<graph::ParameterValue::Bytes>(&buffer->payload)) {
      payload = {bytes->data(), bytes->size()};
    }
    else if (const auto* parameter =
               std::any_cast<graph::ParameterValue>(&buffer->payload)) {
      payload_type    = GRAPH_PAYLOAD_PARAMETER_JSON;
      encoded_payload = ParameterToJson(*parameter).dump();
      payload = {reinterpret_cast<const std::uint8_t*>(encoded_payload.data()),
                 encoded_payload.size()};
    }
    else {
      return graph::Status::Error(
        graph::StatusCode::kInvalidArgument,
        "C ABI supports string, bytes, or ParameterValue payloads");
    }
    const graph_buffer_view_v1 view{
      sizeof(graph_buffer_view_v1),
      1,
      {0, 0},
      {buffer->type_id.data(), buffer->type_id.size()},
      {buffer->stream_id.data(), buffer->stream_id.size()},
      {buffer->trace_id.data(), buffer->trace_id.size()},
      buffer->schema_version,
      payload_type,
      buffer->sequence,
      buffer->timestamp_ns,
      buffer->duration_ns,
      {reinterpret_cast<const std::uint8_t*>(metadata.data()), metadata.size()},
      payload};
    const auto abi_context = MakeContext(context);
    auto emit = [](void*                       opaque,
                   std::uint32_t               port_id,
                   const graph_buffer_view_v1* output) -> graph_status_code {
      auto decoded = DecodeAbiBuffer(output);
      if (!decoded.ok())
        return static_cast<graph_status_code>(decoded.status().Code());
      return static_cast<graph_status_code>(
        static_cast<graph::OutputEmitter*>(opaque)
          ->Push(port_id, std::move(decoded).value())
          .Code());
    };
    if (!table_->chain_with_events)
      return graph::Status::Error(graph::StatusCode::kFailedPrecondition,
                                  "plugin has no data callback");
    auto send = [](void* opaque, std::uint32_t port, const graph_event_view_v1* ev) -> graph_status_code {
      auto decoded = DecodeAbiEvent(ev);
      if (!decoded.ok()) return static_cast<graph_status_code>(decoded.status().Code());
      return static_cast<graph_status_code>(static_cast<graph::OutputEmitter*>(opaque)->SendEvent(port,decoded.value()).Code());
    };
    return CallbackResult(table_->chain_with_events(plugin_context_,instance_,&abi_context,
      input_port_id,&view,emit,&outputs,send,&outputs),"chain");
  }

  graph::Status HandleEvent(graph::PortId         input_port_id,
                            const graph::Event&   event,
                            graph::NodeContext&   context,
                            graph::OutputEmitter& outputs) override
  {
    (void)input_port_id;
    const std::string         fields = ParameterMapToJson(event.fields).dump();
    const graph_event_view_v1 view{
      sizeof(graph_event_view_v1),
      1,
      {0, 0},
      static_cast<std::uint32_t>(event.type),
      0,
      {event.stream_id.data(), event.stream_id.size()},
      event.sequence,
      event.timestamp_ns,
      {reinterpret_cast<const std::uint8_t*>(fields.data()), fields.size()}};
    const auto abi_context = MakeContext(context);
    auto       send_event =
      [](void*                      opaque,
         std::uint32_t              port_id,
         const graph_event_view_v1* output) -> graph_status_code {
      auto decoded = DecodeAbiEvent(output);
      if (!decoded.ok())
        return static_cast<graph_status_code>(decoded.status().Code());
      return static_cast<graph_status_code>(
        static_cast<graph::OutputEmitter*>(opaque)
          ->SendEvent(port_id, decoded.value())
          .Code());
    };
    return CallbackResult(table_->event ? table_->event(plugin_context_,
                                                        instance_,
                                                        &abi_context,
                                                        &view,
                                                        send_event,
                                                        &outputs)
                                        : GRAPH_STATUS_OK,
                          "event");
  }

  graph::Status Produce(graph::NodeContext& context, graph::OutputEmitter& outputs) override
  {
    if (!table_->produce)
      return graph::Status::Error(graph::StatusCode::kFailedPrecondition,"plugin has no Produce callback");
    const auto c = MakeContext(context);
    auto emit = [](void* p, std::uint32_t port, const graph_buffer_view_v1* v) -> graph_status_code {
      auto b = DecodeAbiBuffer(v);
      if (!b.ok()) return static_cast<graph_status_code>(b.status().Code());
      return static_cast<graph_status_code>(static_cast<graph::OutputEmitter*>(p)->Push(port,std::move(b).value()).Code());
    };
    auto send = [](void* p, std::uint32_t port, const graph_event_view_v1* v) -> graph_status_code {
      auto e = DecodeAbiEvent(v);
      if (!e.ok()) return static_cast<graph_status_code>(e.status().Code());
      return static_cast<graph_status_code>(static_cast<graph::OutputEmitter*>(p)->SendEvent(port,e.value()).Code());
    };
    return CallbackResult(table_->produce(plugin_context_,instance_,&c,emit,&outputs,send,&outputs),"produce");
  }

private:
  graph::Status CallbackResult(graph_status_code code, const std::string& operation) const
  {
    auto status = StatusFromCode(code, operation);
    if (!status.IsOk() && table_->last_error) {
      const auto diagnostic = table_->last_error(plugin_context_, instance_);
      if (diagnostic.data && diagnostic.size && diagnostic.size <= 65536)
        return graph::Status::Error(status.Code(), std::string(diagnostic.data, diagnostic.size));
    }
    return status;
  }

  graph::Status Pause(graph::PauseMode    mode,
                      graph::NodeContext& context) override
  {
    const auto abi_context = MakeContext(context);
    return CallbackResult(table_->pause
                            ? table_->pause(plugin_context_,
                                            instance_,
                                            &abi_context,
                                            static_cast<std::uint32_t>(mode))
                            : GRAPH_STATUS_OK,
                          "pause");
  }

  graph::Status Resume(graph::NodeContext& context) override
  {
    const auto abi_context = MakeContext(context);
    return CallbackResult(
      table_->resume ? table_->resume(plugin_context_, instance_, &abi_context)
                     : GRAPH_STATUS_OK,
      "resume");
  }

  graph::Status Stop(graph::StopReason   reason,
                     graph::NodeContext& context) override
  {
    const auto abi_context = MakeContext(context);
    const auto deadline_ns =
      std::chrono::duration_cast<std::chrono::nanoseconds>(
        (std::chrono::steady_clock::now() + std::chrono::seconds(5))
          .time_since_epoch())
        .count();
    return CallbackResult(
      table_->stop ? table_->stop(plugin_context_,
                                  instance_,
                                  &abi_context,
                                  static_cast<std::uint32_t>(reason),
                                  static_cast<std::uint64_t>(deadline_ns))
                   : GRAPH_STATUS_OK,
      "stop");
  }

private:
  graph::Status Create(const std::string& configuration)
  {
    if (instance_) return graph::Status::Ok();
    if (!table_ || !table_->create)
      return graph::Status::Error(graph::StatusCode::kPluginError,
                                  "plugin node has no create callback");
    const graph_blob_view blob{
      reinterpret_cast<const std::uint8_t*>(configuration.data()),
      configuration.size()};
    return CallbackResult(table_->create(plugin_context_, blob, &instance_),
                          "create");
  }

  const graph_node_vtable_v1* table_;
  void*                       plugin_context_;
  void*                       instance_ = nullptr;
};
}   // namespace

namespace graph {
struct PluginLoader::LoadedHandle
  : public std::enable_shared_from_this<LoadedHandle>
{
  std::string                path;
  void*                      so       = nullptr;
  NodeRegistry*              registry = nullptr;
  graph_host_api_v1          host{};
  graph_plugin_descriptor_v1 descriptor{};
  CppPluginShutdownFn        cpp_shutdown = nullptr;
  std::vector<std::string>   types;
  bool                       initialized = false;

  ~LoadedHandle()
  {
    if (initialized) {
      if (cpp_shutdown && registry) cpp_shutdown(*registry);
      if (descriptor.shutdown) descriptor.shutdown(descriptor.plugin_context);
    }
    if (so) dlclose(so);
  }
};

namespace {
void* HostAllocate(std::uint64_t size, void*)
{
  return std::malloc(size);
}

void HostFree(void* memory, void*)
{
  std::free(memory);
}

void HostLog(void*, std::uint32_t, graph_string_view message)
{
  if (message.data &&
      message.size <= static_cast<std::uint64_t>(
                        std::numeric_limits<std::streamsize>::max()))
    std::clog.write(message.data, static_cast<std::streamsize>(message.size))
      << '\n';
}

std::int64_t HostNowNs(void*)
{
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
           std::chrono::steady_clock::now().time_since_epoch())
    .count();
}

std::string DynamicLibraryError(const std::string& fallback)
{
  const char* error = dlerror();
  return error ? error : fallback;
}
}   // namespace

PluginLoader::PluginLoader(NodeRegistry& registry)
  : registry_(registry)
{}

PluginLoader::PluginLoader()
  : owned_registry_(std::make_unique<NodeRegistry>())
  , registry_(*owned_registry_)
{}

graph_status_code PluginLoader::RegisterNode(
  const graph_host_api_v1*        host,
  graph_string_view               name,
  const graph_node_descriptor_v1* abi_descriptor,
  const graph_node_vtable_v1*     table,
  void*                           context)
{
  if (!host || host->struct_size != sizeof(*host) || host->abi_version != 1 ||
      !host->context || !abi_descriptor || !table || !name.data || name.size == 0 ||
      table->struct_size != sizeof(*table) || table->abi_version != 1 ||
      !table->create || !table->destroy || (!table->produce && !table->chain_with_events))
    return GRAPH_STATUS_INVALID_ARGUMENT;
  auto*             handle = static_cast<LoadedHandle*>(host->context);
  const std::string type_name(name.data, name.size);
  NodeDescriptor    descriptor;
  descriptor.type_name = type_name;
  if (abi_descriptor) {
    if (abi_descriptor->struct_size != sizeof(*abi_descriptor) ||
        abi_descriptor->abi_version != 1 ||
        abi_descriptor->max_concurrency == 0)
      return GRAPH_STATUS_INVALID_ARGUMENT;
    descriptor.is_source = table->produce && abi_descriptor->input_count == 0;
    descriptor.max_input_edges = abi_descriptor->max_input_edges;
    if ((abi_descriptor->input_count > 0 && !abi_descriptor->inputs) ||
        (abi_descriptor->output_count > 0 && !abi_descriptor->outputs))
      return GRAPH_STATUS_INVALID_ARGUMENT;
    for (std::uint32_t mode = 0;
         mode <= static_cast<std::uint32_t>(ExecutionMode::kReducer);
         ++mode)
      if (abi_descriptor->execution_modes_mask & (1u << mode))
        descriptor.supported_modes.push_back(static_cast<ExecutionMode>(mode));
    for (std::uint32_t index = 0; index < abi_descriptor->input_count;
         ++index) {
      const auto& abi_port = abi_descriptor->inputs[index];
      if (!abi_port.port_id.data || abi_port.port_id.size == 0 ||
          (abi_port.caps_count > 0 && !abi_port.caps))
        return GRAPH_STATUS_INVALID_ARGUMENT;
      InputPortSpec port;
      port.port_id.assign(abi_port.port_id.data, abi_port.port_id.size);
      port.required = abi_port.policy != 0;
      for (std::uint32_t cap = 0; cap < abi_port.caps_count; ++cap)
        if (!abi_port.caps[cap].data || abi_port.caps[cap].size == 0)
          return GRAPH_STATUS_INVALID_ARGUMENT;
      for (std::uint32_t cap = 0; cap < abi_port.caps_count; ++cap)
        port.caps.types.emplace_back(abi_port.caps[cap].data,
                                     abi_port.caps[cap].size);
      descriptor.inputs.push_back(std::move(port));
    }
    for (std::uint32_t index = 0; index < abi_descriptor->output_count;
         ++index) {
      const auto& abi_port = abi_descriptor->outputs[index];
      if (!abi_port.port_id.data || abi_port.port_id.size == 0 ||
          (abi_port.caps_count > 0 && !abi_port.caps))
        return GRAPH_STATUS_INVALID_ARGUMENT;
      OutputPortSpec port;
      port.port_id.assign(abi_port.port_id.data, abi_port.port_id.size);
      for (std::uint32_t cap = 0; cap < abi_port.caps_count; ++cap)
        if (!abi_port.caps[cap].data || abi_port.caps[cap].size == 0)
          return GRAPH_STATUS_INVALID_ARGUMENT;
      for (std::uint32_t cap = 0; cap < abi_port.caps_count; ++cap)
        port.caps.types.emplace_back(abi_port.caps[cap].data,
                                     abi_port.caps[cap].size);
      descriptor.outputs.push_back(std::move(port));
    }
    if (abi_descriptor->threading_model >
        static_cast<std::uint32_t>(ThreadingModel::kConcurrent))
      return GRAPH_STATUS_INVALID_ARGUMENT;
    descriptor.threading_model =
      static_cast<ThreadingModel>(abi_descriptor->threading_model);
    descriptor.max_concurrency = abi_descriptor->max_concurrency;
    for (std::uint32_t mode = 0;
         mode <= static_cast<std::uint32_t>(PauseMode::kSafeHold);
         ++mode)
      if (abi_descriptor->pause_modes_mask & (1u << mode))
        descriptor.supported_pause_modes.push_back(
          static_cast<PauseMode>(mode));
    if (abi_descriptor->dynamic_parameter_capability >
        static_cast<std::uint32_t>(DynamicParameterCapability::kBetweenTasks))
      return GRAPH_STATUS_INVALID_ARGUMENT;
    descriptor.dynamic_parameter_capability =
      static_cast<DynamicParameterCapability>(
        abi_descriptor->dynamic_parameter_capability);
    if (abi_descriptor->parameter_count > 0 && !abi_descriptor->parameters)
      return GRAPH_STATUS_INVALID_ARGUMENT;
    if (abi_descriptor->description.data &&
        abi_descriptor->description.size > 0)
      descriptor.description.assign(abi_descriptor->description.data,
                                    abi_descriptor->description.size);
    for (std::uint32_t index = 0; index < abi_descriptor->parameter_count;
         ++index) {
      const auto& abi_parameter = abi_descriptor->parameters[index];
      if (!abi_parameter.name.data || abi_parameter.name.size == 0 ||
          abi_parameter.kind >
            static_cast<std::uint32_t>(ParameterKind::kObject))
        return GRAPH_STATUS_INVALID_ARGUMENT;
      if (abi_parameter.required > 1)
        return GRAPH_STATUS_INVALID_ARGUMENT;
      ParameterSpec parameter;
      parameter.name.assign(abi_parameter.name.data, abi_parameter.name.size);
      parameter.kind = static_cast<ParameterKind>(abi_parameter.kind);
      parameter.required = abi_parameter.required != 0;
      if (abi_parameter.description.data &&
          abi_parameter.description.size > 0)
        parameter.description.assign(abi_parameter.description.data,
                                     abi_parameter.description.size);
      if (abi_parameter.default_json.data &&
          abi_parameter.default_json.size > 0) {
        try {
          parameter.default_value = ParameterFromJson(
            Json::parse(abi_parameter.default_json.data,
                        abi_parameter.default_json.data +
                          abi_parameter.default_json.size));
        }
        catch (const std::exception&) {
          return GRAPH_STATUS_INVALID_ARGUMENT;
        }
      }
      descriptor.parameters.push_back(std::move(parameter));
    }
  }
  const auto status =
    handle->registry->Register(std::move(descriptor), [table, context] {
      return std::make_unique<AbiNode>(table, context);
    });
  return static_cast<graph_status_code>(status.Code());
}

Status PluginLoader::Load(const std::string& path, const std::string& expected_name,
                          const std::string& expected_version)
{
  std::lock_guard<std::mutex> lock(mutex_);
  if (path.empty())
    return Status::Error(StatusCode::kInvalidArgument, "plugin path is empty");
  if (std::find(plugins_.begin(), plugins_.end(), path) != plugins_.end())
    return Status::Error(StatusCode::kAlreadyExists, "plugin already loaded");
  void* library = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!library)
    return Status::Error(StatusCode::kPluginError,
                         DynamicLibraryError("dlopen failed"));
  dlerror();
  auto initialize = reinterpret_cast<graph_status_code (*)(
    const graph_host_api_v1*, graph_plugin_descriptor_v1*)>(
    dlsym(library, "graph_plugin_init_v1"));
  if (!initialize) {
    const auto error = DynamicLibraryError("graph_plugin_init_v1 not found");
    dlclose(library);
    return Status::Error(StatusCode::kPluginError, error);
  }
  auto handle                = std::make_shared<LoadedHandle>();
  handle->path               = path;
  handle->so                 = library;
  handle->registry           = &registry_;
  handle->host.struct_size   = sizeof(graph_host_api_v1);
  handle->host.abi_version   = 1;
  handle->host.context       = handle.get();
  handle->host.alloc         = &HostAllocate;
  handle->host.free          = &HostFree;
  handle->host.register_node = &PluginLoader::RegisterNode;
  handle->host.log           = &HostLog;
  handle->host.now_ns        = &HostNowNs;
  registry_.BeginOwnedRegistration(handle);
  graph_status_code code = GRAPH_STATUS_PLUGIN_ERROR;
  try {
    code = initialize(&handle->host, &handle->descriptor);
  }
  catch (...) {
    code = GRAPH_STATUS_PLUGIN_ERROR;
  }
  if (code == GRAPH_STATUS_OK &&
      (handle->descriptor.struct_size != sizeof(graph_plugin_descriptor_v1) ||
       handle->descriptor.abi_version != 1 ||
       handle->descriptor.min_host_abi != 1 ||
       handle->descriptor.max_host_abi != 1))
    code = GRAPH_STATUS_PLUGIN_ERROR;
  std::string identity_error;
  if (code == GRAPH_STATUS_OK) {
    const auto matches = [](graph_string_view actual, const std::string& expected) {
      return expected.empty() || (actual.data && actual.size == expected.size() &&
        std::string_view(actual.data, actual.size) == expected);
    };
    if (!matches(handle->descriptor.plugin_name, expected_name) ||
        !matches(handle->descriptor.plugin_version, expected_version)) {
      identity_error = "plugin identity differs from manifest: " + path +
                       " (expected " + expected_name + "@" + expected_version + ")";
      code = GRAPH_STATUS_PLUGIN_ERROR;
    }
  }
  if (code == GRAPH_STATUS_OK && handle->descriptor.register_types) {
    try {
      code = handle->descriptor.register_types(
        &handle->host, handle->descriptor.plugin_context);
    }
    catch (...) {
      code = GRAPH_STATUS_PLUGIN_ERROR;
    }
  }
  registry_.EndOwnedRegistration();
  handle->types = registry_.TypesOwnedBy(handle);
  if (code != GRAPH_STATUS_OK) {
    for (const auto& type : handle->types)
      registry_.UnregisterOwned(type, handle);
    return identity_error.empty() ? StatusFromCode(code, "initialization") :
      Status::Error(StatusCode::kPluginError, identity_error);
  }
  handle->initialized = true;
  handles_.push_back(handle);
  plugins_.push_back(path);
  return Status::Ok();
}

Status PluginLoader::LoadCpp(const std::string& path)
{
  std::lock_guard<std::mutex> lock(mutex_);
  if (path.empty())
    return Status::Error(StatusCode::kInvalidArgument, "plugin path is empty");
  if (std::find(plugins_.begin(), plugins_.end(), path) != plugins_.end())
    return Status::Error(StatusCode::kAlreadyExists, "plugin already loaded");
  void* library = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!library)
    return Status::Error(StatusCode::kPluginError,
                         DynamicLibraryError("dlopen failed"));
  auto register_plugin = reinterpret_cast<CppPluginRegisterFn>(
    dlsym(library, "graph_cpp_plugin_register"));
  if (!register_plugin) {
    const auto error =
      DynamicLibraryError("graph_cpp_plugin_register not found");
    dlclose(library);
    return Status::Error(StatusCode::kPluginError, error);
  }
  auto handle          = std::make_shared<LoadedHandle>();
  handle->path         = path;
  handle->so           = library;
  handle->registry     = &registry_;
  handle->cpp_shutdown = reinterpret_cast<CppPluginShutdownFn>(
    dlsym(library, "graph_cpp_plugin_shutdown"));
  registry_.BeginOwnedRegistration(handle);
  Status status = Status::Error(StatusCode::kPluginError,
                                "C++ plugin registration threw");
  try {
    status = register_plugin(registry_);
  }
  catch (const std::exception& exception) {
    status = Status::Error(StatusCode::kPluginError,
                           std::string("C++ plugin registration threw: ") +
                             exception.what());
  }
  catch (...) {
    // Keep the generic plugin-error status above.
  }
  registry_.EndOwnedRegistration();
  handle->types = registry_.TypesOwnedBy(handle);
  if (!status.IsOk()) {
    for (const auto& type : handle->types)
      registry_.UnregisterOwned(type, handle);
    return status;
  }
  handle->initialized = true;
  handles_.push_back(handle);
  plugins_.push_back(path);
  return Status::Ok();
}

Status PluginLoader::Unload(const std::string& path)
{
  std::shared_ptr<LoadedHandle> released;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto plugin = std::find(plugins_.begin(), plugins_.end(), path);
    if (plugin == plugins_.end())
      return Status::Error(StatusCode::kNotFound, "plugin not loaded");
    const auto handle =
      std::find_if(handles_.begin(), handles_.end(), [&](const auto& item) {
        return item->path == path;
      });
    if (handle == handles_.end())
      return Status::Error(StatusCode::kInternal, "plugin handle missing");
    for (const auto& type : (*handle)->types) {
      const auto status = registry_.UnregisterOwned(type, *handle);
      if (!status.IsOk() && status.Code() != StatusCode::kNotFound &&
          status.Code() != StatusCode::kFailedPrecondition)
        return status;
    }
    released = std::move(*handle);
    handles_.erase(handle);
    plugins_.erase(plugin);
  }
  // The shared library closes here only when no node instance retains its
  // ownership lease. Existing nodes therefore remain callable after Unload.
  released.reset();
  return Status::Ok();
}

std::vector<std::string> PluginLoader::LoadedPlugins() const
{
  std::lock_guard<std::mutex> lock(mutex_);
  return plugins_;
}

PluginLoader::~PluginLoader()
{
  for (;;) {
    std::string path;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (plugins_.empty()) break;
      path = plugins_.back();
    }
    Unload(path);
  }
}
}   // namespace graph
