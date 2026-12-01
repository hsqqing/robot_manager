#include "graph/plugin/plugin_sdk.h"
#include "tests/support/test.h"
#include <atomic>
#include <thread>
namespace {
class EchoNode final : public graph::Node {
 public:
  graph::Status HandleData(graph::PortId port,const graph::BufferPtr& b,graph::NodeContext&,graph::OutputEmitter& out) override {
    auto s=out.Push(port,b); return s.IsOk() ? out.Complete(port) : s;
  }
};
class WaitNode final : public graph::Node {
 public:
  graph::Status HandleData(graph::PortId,const graph::BufferPtr&,graph::NodeContext& c,graph::OutputEmitter&) override {
    const auto end=std::chrono::steady_clock::now()+std::chrono::seconds(1);
    while (!c.cancellation()->IsCancelled() && std::chrono::steady_clock::now()<end)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return graph::Status::Error(c.cancellation()->IsCancelled() ? graph::StatusCode::kCancelled : graph::StatusCode::kDeadlineExceeded,"wait ended");
  }
};
void BridgeContracts() {
  using namespace graph;
  auto* t=sdk::NodeBridge<EchoNode>::Vtable(); void* instance=nullptr;
  GRAPH_EXPECT_EQ(t->create(nullptr,{},&instance),GRAPH_STATUS_OK);
  const std::string malformed="{";
  GRAPH_EXPECT_EQ(t->configure(nullptr,instance,{reinterpret_cast<const std::uint8_t*>(malformed.data()),malformed.size()}),GRAPH_STATUS_INVALID_ARGUMENT);
  const auto diagnostic = t->last_error(nullptr, instance);
  GRAPH_EXPECT_TRUE(diagnostic.data && std::string(diagnostic.data, diagnostic.size).find("JSON") != std::string::npos);
  graph_node_context_v1 ctx{}; ctx.struct_size=sizeof(ctx); ctx.abi_version=1;
  const std::string payload=R"({"nested":[1,true,{"$bytes":[0,255]}]})";
  graph_buffer_view_v1 input{}; input.struct_size=sizeof(input); input.abi_version=1;
  input.type_id={"test",4}; input.schema_version=1; input.payload_type=GRAPH_PAYLOAD_PARAMETER_JSON;
  input.payload={reinterpret_cast<const std::uint8_t*>(payload.data()),payload.size()};
  struct Results { BufferPtr data; bool eos=false; std::uint32_t port=0; } results;
  auto emit=[](void* p,std::uint32_t port,const graph_buffer_view_v1* b) -> graph_status_code {
    auto* r=static_cast<Results*>(p); r->data=sdk::ParseBuffer(b); r->port=port; return GRAPH_STATUS_OK;
  };
  auto send=[](void* p,std::uint32_t port,const graph_event_view_v1* v) -> graph_status_code {
    auto* r=static_cast<Results*>(p); r->eos=sdk::ParseEvent(v).type==EventType::kEos && port==7; return GRAPH_STATUS_OK;
  };
  GRAPH_EXPECT_EQ(t->chain_with_events(nullptr,instance,&ctx,7,&input,emit,&results,send,&results),GRAPH_STATUS_OK);
  GRAPH_EXPECT_EQ(results.port,std::uint32_t{7}); GRAPH_EXPECT_TRUE(results.eos);
  const auto* decoded=std::any_cast<ParameterValue>(&results.data->payload);
  GRAPH_EXPECT_TRUE(decoded && decoded->GetIf<ParameterMap>());
  GRAPH_EXPECT_EQ(decoded->GetIf<ParameterMap>()->at("nested").GetIf<ParameterArray>()->size(),std::size_t{3});
  GRAPH_EXPECT_EQ(t->chain_with_events(nullptr,instance,&ctx,7,nullptr,emit,&results,send,&results),GRAPH_STATUS_INVALID_ARGUMENT);
  GRAPH_EXPECT_EQ(t->destroy(nullptr,instance),GRAPH_STATUS_OK);
  std::atomic<bool> cancelled{false}; ctx.cancellation_context=&cancelled;
  ctx.struct_size=sizeof(ctx)-1;
  bool rejected=false;
  try { sdk::NodeContextAdapter invalid(&ctx); }
  catch (const std::invalid_argument&) { rejected=true; }
  GRAPH_EXPECT_TRUE(rejected);
  ctx.struct_size=sizeof(ctx);
  ctx.is_cancelled=[](void* p) -> std::uint32_t { return static_cast<std::atomic<bool>*>(p)->load(); };
  auto* wait=sdk::NodeBridge<WaitNode>::Vtable(); void* node=nullptr; wait->create(nullptr,{},&node);
  graph_status_code result=GRAPH_STATUS_INTERNAL;
  std::thread worker([&] { result=wait->chain_with_events(nullptr,node,&ctx,0,&input,nullptr,nullptr,nullptr,nullptr); });
  std::this_thread::sleep_for(std::chrono::milliseconds(10)); cancelled=true; worker.join();
  GRAPH_EXPECT_EQ(result,GRAPH_STATUS_CANCELLED); wait->destroy(nullptr,node);
}
}
int main() { return graph::test::Run("plugin/cpp-abi-bridge",&BridgeContracts); }
