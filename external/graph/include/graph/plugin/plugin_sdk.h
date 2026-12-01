#ifndef GRAPH_PLUGIN_PLUGIN_SDK_H_
#define GRAPH_PLUGIN_PLUGIN_SDK_H_

#include "graph/plugin/abi/plugin_api.h"
#include "graph/plugin/node_registry.h"
#include <condition_variable>
#include <cstddef>
#include <stdexcept>
#include <thread>
#include <type_traits>

namespace graph::sdk {
ParameterMap ParseParametersFromJson(graph_blob_view);
BufferPtr    ParseBuffer(const graph_buffer_view_v1*);
Event        ParseEvent(const graph_event_view_v1*);
Status       EmitBuffer(graph_emit_buffer_fn, void*, PortId, BufferPtr);
Status       EmitEvent(graph_send_event_fn, void*, PortId, const Event&);

inline graph_status_code ToCode(const Status& s)
{
  return static_cast<graph_status_code>(s.Code());
}

inline Status ToStatus(graph_status_code code, std::string message = {})
{
  if (code < GRAPH_STATUS_OK || code > GRAPH_STATUS_CLOSED)
    code = GRAPH_STATUS_INTERNAL;
  return code == GRAPH_STATUS_OK
           ? Status::Ok()
           : Status::Error(static_cast<StatusCode>(code), std::move(message));
}

class NodeContextAdapter final : public NodeContext
{
public:
  explicit NodeContextAdapter(const graph_node_context_v1*);
  ~NodeContextAdapter() override;

  const std::string& workflow_id() const noexcept override
  {
    return workflow_id_;
  }

  const std::string& node_id() const noexcept override { return node_id_; }

  CancellationToken* cancellation() noexcept override { return &cancellation_; }

  MessageBus* message_bus() noexcept override { return nullptr; }

  const void* ResolveService(std::string_view name,
                             std::uint32_t    version) const noexcept override;

private:
  const graph_node_context_v1* raw_;
  std::string                  workflow_id_, node_id_;
  CancellationToken            cancellation_;
  std::mutex                   mutex_;
  std::condition_variable      wake_;
  bool                         done_ = false;
  std::thread                  poller_;
};

inline OutputEmitter MakeEmitter(graph_emit_buffer_fn emit,
                                 void*                eu,
                                 graph_send_event_fn  send,
                                 void*                su)
{
  return OutputEmitter(
    [=](PortId p, BufferPtr b) {
      return EmitBuffer(emit, eu, p, std::move(b));
    },
    [=](PortId p, const Event& e) { return EmitEvent(send, su, p, e); });
}

inline thread_local std::string callback_error;

inline void SaveError(const char* message) noexcept
{
  try {
    callback_error = message;
  }
  catch (...) {
    callback_error.clear();
  }
}

template<typename Fn> graph_status_code Boundary(Fn&& fn) noexcept
{
  callback_error.clear();
  try {
    const auto status = fn();
    if (!status.IsOk()) SaveError(status.Message().c_str());
    return ToCode(status);
  }
  catch (const std::invalid_argument& error) {
    SaveError(error.what());
    return GRAPH_STATUS_INVALID_ARGUMENT;
  }
  catch (const std::bad_any_cast& error) {
    SaveError(error.what());
    return GRAPH_STATUS_INVALID_ARGUMENT;
  }
  catch (const std::exception& error) {
    SaveError(error.what());
    return GRAPH_STATUS_INTERNAL;
  }
  catch (...) {
    SaveError("plugin callback threw");
    return GRAPH_STATUS_INTERNAL;
  }
}

template<typename T> struct NodeBridge
{
  static_assert(std::is_base_of_v<Node, T>);

  static graph_status_code GRAPH_CALL Create(void*, graph_blob_view, void** out)
  {
    if (!out) return GRAPH_STATUS_INVALID_ARGUMENT;
    *out = nullptr;
    return Boundary([&] {
      *out = new T();
      return Status::Ok();
    });
  }

  static graph_status_code GRAPH_CALL Configure(void*,
                                                void*           n,
                                                graph_blob_view cfg)
  {
    return Boundary([&] {
      if (!n) throw std::invalid_argument("null instance");
      return static_cast<T*>(n)->Configure(ParseParametersFromJson(cfg));
    });
  }

#define GRAPH_SDK_LIFECYCLE(name)                           \
  static graph_status_code GRAPH_CALL name(                 \
    void*, void* n, const graph_node_context_v1* c)         \
  {                                                         \
    return Boundary([&] {                                   \
      if (!n) throw std::invalid_argument("null instance"); \
      NodeContextAdapter ctx(c);                            \
      return static_cast<T*>(n)->name(ctx);                 \
    });                                                     \
  }
  GRAPH_SDK_LIFECYCLE(Prepare)
  GRAPH_SDK_LIFECYCLE(Start)
  GRAPH_SDK_LIFECYCLE(Resume)
#undef GRAPH_SDK_LIFECYCLE

  static graph_status_code GRAPH_CALL
  ChainWithEvents(void*,
                  void*                        n,
                  const graph_node_context_v1* c,
                  std::uint32_t                port,
                  const graph_buffer_view_v1*  b,
                  graph_emit_buffer_fn         emit,
                  void*                        eu,
                  graph_send_event_fn          send,
                  void*                        su)
  {
    return Boundary([&] {
      if (!n) throw std::invalid_argument("null instance");
      NodeContextAdapter ctx(c);
      auto               out = MakeEmitter(emit, eu, send, su);
      return static_cast<T*>(n)->HandleData(port, ParseBuffer(b), ctx, out);
    });
  }

  static graph_status_code GRAPH_CALL Produce(void*,
                                              void*                        n,
                                              const graph_node_context_v1* c,
                                              graph_emit_buffer_fn         emit,
                                              void*                        eu,
                                              graph_send_event_fn          send,
                                              void*                        su)
  {
    return Boundary([&] {
      if (!n) throw std::invalid_argument("null instance");
      NodeContextAdapter ctx(c);
      auto               out = MakeEmitter(emit, eu, send, su);
      return static_cast<T*>(n)->Produce(ctx, out);
    });
  }

  static graph_status_code GRAPH_CALL OnEvent(void*,
                                              void*                        n,
                                              const graph_node_context_v1* c,
                                              const graph_event_view_v1*   e,
                                              graph_send_event_fn          send,
                                              void*                        su)
  {
    return Boundary([&] {
      if (!n) throw std::invalid_argument("null instance");
      NodeContextAdapter ctx(c);
      auto               out = MakeEmitter(nullptr, nullptr, send, su);
      return static_cast<T*>(n)->HandleEvent(
        kInvalidPortId, ParseEvent(e), ctx, out);
    });
  }

  static graph_status_code GRAPH_CALL Pause(void*,
                                            void*                        n,
                                            const graph_node_context_v1* c,
                                            std::uint32_t                mode)
  {
    return Boundary([&] {
      if (!n || mode > 3) throw std::invalid_argument("invalid pause");
      NodeContextAdapter ctx(c);
      return static_cast<T*>(n)->Pause(static_cast<PauseMode>(mode), ctx);
    });
  }

  static graph_status_code GRAPH_CALL Stop(void*,
                                           void*                        n,
                                           const graph_node_context_v1* c,
                                           std::uint32_t                reason,
                                           std::uint64_t)
  {
    return Boundary([&] {
      if (!n || reason > 5) throw std::invalid_argument("invalid stop");
      NodeContextAdapter ctx(c);
      return static_cast<T*>(n)->Stop(static_cast<StopReason>(reason), ctx);
    });
  }

  static graph_status_code GRAPH_CALL Destroy(void*, void* n)
  {
    return Boundary([&] {
      delete static_cast<T*>(n);
      return Status::Ok();
    });
  }

  static graph_string_view GRAPH_CALL LastError(void*, void*)
  {
    return {callback_error.data(), callback_error.size()};
  }

  static const graph_node_vtable_v1* Vtable()
  {
    static const auto v = [] {
      graph_node_vtable_v1 t{};
      t.struct_size       = sizeof(t);
      t.abi_version       = 1;
      t.create            = Create;
      t.configure         = Configure;
      t.prepare           = Prepare;
      t.start             = Start;
      t.event             = OnEvent;
      t.pause             = Pause;
      t.resume            = Resume;
      t.stop              = Stop;
      t.destroy           = Destroy;
      t.produce           = Produce;
      t.chain_with_events = ChainWithEvents;
      t.last_error        = LastError;
      return t;
    }();
    return &v;
  }
};

template<typename T>
graph_status_code FillPluginDescriptorSimple(const char*              name,
                                             const char*              version,
                                             const graph_host_api_v1* host,
                                             graph_plugin_descriptor_v1* desc,
                                             bool          source = false,
                                             std::uint32_t max_input_edges = 0)
{
  if (!host || !desc || host->struct_size != sizeof(*host) ||
      host->abi_version != 1 || !host->register_node)
    return GRAPH_STATUS_INVALID_ARGUMENT;

  // One descriptor per T. Each shared module exports one concrete node type.
  struct Registration
  {
    std::string   name, version;
    bool          source;
    std::uint32_t max_input_edges;
  };

  static const Registration registration{
    name, version, source, max_input_edges};
  *desc              = {};
  desc->struct_size  = sizeof(*desc);
  desc->abi_version  = 1;
  desc->min_host_abi = desc->max_host_abi = 1;
  desc->plugin_name    = {registration.name.data(), registration.name.size()};
  desc->plugin_version = {registration.version.data(),
                          registration.version.size()};
  desc->plugin_context = const_cast<Registration*>(&registration);
  desc->register_types = [](const graph_host_api_v1* h,
                            void*                    p) -> graph_status_code {
    auto*                                 r = static_cast<Registration*>(p);
    static const graph_port_descriptor_v1 input{
      {"in", 2}, nullptr, 0, GRAPH_PORT_OPTIONAL};
    static const graph_port_descriptor_v1 output{{"out", 3}, nullptr, 0, 0};
    graph_node_descriptor_v1              d{};
    d.struct_size = sizeof(d);
    d.abi_version = 1;
    d.execution_modes_mask =
      (1u << GRAPH_EXECUTION_STREAMING) | (1u << GRAPH_EXECUTION_PER_INPUT);
    d.inputs          = r->source ? nullptr : &input;
    d.input_count     = r->source ? 0 : 1;
    d.outputs         = &output;
    d.output_count    = 1;
    d.max_concurrency = 1;
    d.max_input_edges = r->max_input_edges;
    return h->register_node(h,
                            {r->name.data(), r->name.size()},
                            &d,
                            NodeBridge<T>::Vtable(),
                            nullptr);
  };
  return GRAPH_STATUS_OK;
}
}   // namespace graph::sdk

namespace graph {
// C++ plugin entry point. Use only when the plugin is built with the same
// compiler/standard-library ABI as the host.
using CppPluginRegisterFn = Status (*)(NodeRegistry&);
using CppPluginShutdownFn = void (*)(NodeRegistry&);
}   // namespace graph

#define GRAPH_CPP_PLUGIN_EXPORT extern "C" GRAPH_PLUGIN_EXPORT
#define GRAPH_CPP_PLUGIN_INIT(name)                                \
  GRAPH_CPP_PLUGIN_EXPORT graph::Status graph_cpp_plugin_register( \
    graph::NodeRegistry& registry)
#define GRAPH_CPP_PLUGIN_SHUTDOWN                         \
  GRAPH_CPP_PLUGIN_EXPORT void graph_cpp_plugin_shutdown( \
    graph::NodeRegistry& registry)

#endif
