#include "graph/plugin/plugin_sdk.h"
#include "tests/support/runtime_service.h"

namespace {
class RuntimeSource final : public graph::Node
{
public:
  graph::Status Prepare(graph::NodeContext& context) override
  {
    const auto* value = static_cast<const graph_test_value_v1*>(
      context.ResolveService(GRAPH_TEST_VALUE_SERVICE, 1));
    if (!value || value->struct_size != sizeof(*value) ||
        value->abi_version != 1 ||
        context.ResolveService(GRAPH_TEST_VALUE_SERVICE, 2)) {
      return graph::Status::Error(graph::StatusCode::kFailedPrecondition,
                                  "runtime service missing or incompatible");
    }
    value_ = value;
    return graph::Status::Ok();
  }

  graph::Status HandleData(graph::PortId,
                           const graph::BufferPtr&,
                           graph::NodeContext&,
                           graph::OutputEmitter&) override
  {
    return graph::Status::Error(graph::StatusCode::kFailedPrecondition,
                                "source node");
  }

  graph::Status Produce(graph::NodeContext&, graph::OutputEmitter& out) override
  {
    graph::Buffer b;
    b.type_id = "test.Value";
    b.payload = graph::ParameterValue(value_->value);
    return out.Push(1, graph::MakeBuffer(std::move(b)));
  }

private:
  const graph_test_value_v1* value_ = nullptr;
};
}   // namespace

extern "C" GRAPH_PLUGIN_EXPORT graph_status_code GRAPH_CALL
graph_plugin_init_v1(const graph_host_api_v1*    host,
                     graph_plugin_descriptor_v1* desc)
{
  return graph::sdk::FillPluginDescriptorSimple<RuntimeSource>(
    "test.runtime_source", "1.0.0", host, desc, true);
}
