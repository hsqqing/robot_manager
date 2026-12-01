#include "graph/plugin/plugin_sdk.h"
#include <limits>
#include <nlohmann/json.hpp>
namespace graph::sdk {
namespace {
using J = nlohmann::json;
std::string Text(graph_string_view v) {
  if (v.size && !v.data) throw std::invalid_argument("null string data");
  return v.size ? std::string(v.data,v.size) : std::string();
}
J Json(graph_blob_view b) {
  if (b.size && !b.data) throw std::invalid_argument("null blob data");
  try { return b.size ? J::parse(b.data,b.data+b.size) : J::object(); }
  catch (...) { throw std::invalid_argument("invalid JSON blob"); }
}
ParameterValue From(const J& j) {
  if (j.is_null()) return nullptr;
  if (j.is_boolean()) return j.get<bool>();
  if (j.is_number_unsigned()) { auto v = j.get<std::uint64_t>(); if (v > std::uint64_t(INT64_MAX)) throw std::invalid_argument("integer overflow"); return std::int64_t(v); }
  if (j.is_number_integer()) return j.get<std::int64_t>();
  if (j.is_number_float()) return j.get<double>();
  if (j.is_string()) return j.get<std::string>();
  if (j.is_array()) { ParameterArray a; for (const auto& x : j) a.push_back(From(x)); return a; }
  if (j.size() == 1 && j.contains("$bytes")) return j.at("$bytes").get<ParameterValue::Bytes>();
  ParameterObject o; for (auto it=j.begin();it!=j.end();++it) o.emplace(it.key(),From(it.value())); return o;
}
J To(const ParameterValue& p) {
  return std::visit([](const auto& v) -> J {
    using T = std::decay_t<decltype(v)>;
    if constexpr (std::is_same_v<T,ParameterArray>) { J a=J::array(); for (const auto& x:v) a.push_back(To(x)); return a; }
    else if constexpr (std::is_same_v<T,ParameterObject>) { J o=J::object(); for (const auto& x:v) o[x.first]=To(x.second); return o; }
    else if constexpr (std::is_same_v<T,ParameterValue::Bytes>) return J{{"$bytes",v}};
    else return J(v);
  },p.storage());
}
Status Code(graph_status_code c) {
  if (c < 0 || c > 17) c=16;
  return c ? Status::Error(static_cast<StatusCode>(c),"ABI emitter failed") : Status::Ok();
}
}
ParameterMap ParseParametersFromJson(graph_blob_view b) {
  if (!b.size) return {};
  auto p=From(Json(b)); auto* o=p.GetIf<ParameterObject>();
  if (!o) throw std::invalid_argument("parameters must be an object");
  return *o;
}
BufferPtr ParseBuffer(const graph_buffer_view_v1* v) {
  if (!v || v->struct_size != sizeof(*v) || v->abi_version != 1 || (!v->payload.data && v->payload.size)) throw std::invalid_argument("invalid ABI buffer");
  Buffer b; b.type_id=Text(v->type_id); b.stream_id=Text(v->stream_id); b.trace_id=Text(v->trace_id);
  b.schema_version=v->schema_version; b.sequence=v->sequence; b.timestamp_ns=v->timestamp_ns; b.duration_ns=v->duration_ns;
  b.metadata=ParseParametersFromJson(v->metadata_json);
  if (v->payload_type==GRAPH_PAYLOAD_UTF8) b.payload=v->payload.size ? std::string(reinterpret_cast<const char*>(v->payload.data),v->payload.size) : std::string();
  else if (v->payload_type==GRAPH_PAYLOAD_BYTES) {
    ParameterValue::Bytes bytes; if (v->payload.size) bytes.assign(v->payload.data,v->payload.data+v->payload.size); b.payload=std::move(bytes);
  } else if (v->payload_type==GRAPH_PAYLOAD_PARAMETER_JSON && v->payload.size) b.payload=From(Json(v->payload));
  else throw std::invalid_argument("unsupported payload type");
  return MakeBuffer(std::move(b));
}
Event ParseEvent(const graph_event_view_v1* v) {
  if (!v || v->struct_size != sizeof(*v) || v->abi_version != 1 || v->type > GRAPH_EVENT_CUSTOM) throw std::invalid_argument("invalid ABI event");
  Event e; e.type=static_cast<EventType>(v->type); e.stream_id=Text(v->stream_id); e.sequence=v->sequence; e.timestamp_ns=v->timestamp_ns; e.fields=ParseParametersFromJson(v->fields_json); return e;
}
Status EmitBuffer(graph_emit_buffer_fn fn,void* user,PortId port,BufferPtr b) {
  if (!fn || !b) return Status::Error(StatusCode::kFailedPrecondition,"missing ABI emitter/buffer");
  const auto meta=To(ParameterValue(b->metadata)).dump(); std::string payload;
  graph_buffer_view_v1 v{}; v.struct_size=sizeof(v); v.abi_version=1;
  v.type_id={b->type_id.data(),b->type_id.size()}; v.stream_id={b->stream_id.data(),b->stream_id.size()}; v.trace_id={b->trace_id.data(),b->trace_id.size()};
  v.schema_version=b->schema_version; v.sequence=b->sequence; v.timestamp_ns=b->timestamp_ns; v.duration_ns=b->duration_ns;
  v.metadata_json={reinterpret_cast<const std::uint8_t*>(meta.data()),meta.size()};
  if (auto* s=std::any_cast<std::string>(&b->payload)) { v.payload_type=GRAPH_PAYLOAD_UTF8; payload=*s; }
  else if (auto* bytes=std::any_cast<ParameterValue::Bytes>(&b->payload)) { v.payload_type=GRAPH_PAYLOAD_BYTES; payload.assign(bytes->begin(),bytes->end()); }
  else if (auto* p=std::any_cast<ParameterValue>(&b->payload)) { v.payload_type=GRAPH_PAYLOAD_PARAMETER_JSON; payload=To(*p).dump(); }
  else return Status::Error(StatusCode::kInvalidArgument,"C ABI payload must be string, bytes or ParameterValue");
  v.payload={reinterpret_cast<const std::uint8_t*>(payload.data()),payload.size()}; return Code(fn(user,port,&v));
}
Status EmitEvent(graph_send_event_fn fn,void* user,PortId port,const Event& e) {
  if (!fn) return Status::Error(StatusCode::kFailedPrecondition,"missing ABI event emitter");
  const auto json=To(ParameterValue(e.fields)).dump();
  graph_event_view_v1 v{}; v.struct_size=sizeof(v); v.abi_version=1; v.type=static_cast<std::uint32_t>(e.type);
  v.stream_id={e.stream_id.data(),e.stream_id.size()}; v.sequence=e.sequence; v.timestamp_ns=e.timestamp_ns;
  v.fields_json={reinterpret_cast<const std::uint8_t*>(json.data()),json.size()}; return Code(fn(user,port,&v));
}
NodeContextAdapter::NodeContextAdapter(const graph_node_context_v1* c) : raw_(c) {
  if (!c || c->struct_size != sizeof(*c) || c->abi_version!=1) throw std::invalid_argument("invalid node context");
  workflow_id_=Text(c->workflow_id); node_id_=Text(c->node_id);
  if (c->cancelled) cancellation_.Cancel();
  if (c->is_cancelled) poller_=std::thread([this,c] {
    std::unique_lock<std::mutex> lock(mutex_);
    while (!done_) { if (c->is_cancelled(c->cancellation_context)) { cancellation_.Cancel(); return; } wake_.wait_for(lock,std::chrono::milliseconds(2)); }
  });
}
const void* NodeContextAdapter::ResolveService(std::string_view name,
                                               std::uint32_t version) const noexcept {
  if (!raw_->resolve_service) return nullptr;
  return raw_->resolve_service(raw_->services_context, {name.data(), name.size()}, version);
}
NodeContextAdapter::~NodeContextAdapter() {
  { std::lock_guard<std::mutex> lock(mutex_); done_=true; wake_.notify_all(); }
  if (poller_.joinable()) poller_.join();
}
}
