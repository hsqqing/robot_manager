#ifndef GRAPH_RUNTIME_RUNTIME_CONTEXT_H_
#define GRAPH_RUNTIME_RUNTIME_CONTEXT_H_

#include "graph/runtime/node_runner.h"
#include "graph/runtime/queue.h"
#include <string>

namespace graph {
class MessageBus;

class RuntimeContext final : public NodeContext
{
public:
  RuntimeContext(std::string                            workflow_id,
                 std::string                            node_id,
                 CancellationToken*                     cancellation,
                 MessageBus*                            message_bus,
                 std::shared_ptr<const RuntimeServices> services = {})
    : workflow_id_(std::move(workflow_id))
    , node_id_(std::move(node_id))
    , cancellation_(cancellation)
    , message_bus_(message_bus)
    , services_(std::move(services))
  {}

  const std::string& workflow_id() const noexcept override
  {
    return workflow_id_;
  }

  const std::string& node_id() const noexcept override { return node_id_; }

  CancellationToken* cancellation() noexcept override { return cancellation_; }

  MessageBus* message_bus() noexcept override { return message_bus_; }

  const void* ResolveService(std::string_view name,
                             std::uint32_t    version) const noexcept override
  {
    return services_ ? services_->Resolve(name, version) : nullptr;
  }

private:
  std::string                            workflow_id_;
  std::string                            node_id_;
  CancellationToken*                     cancellation_;
  MessageBus*                            message_bus_;
  std::shared_ptr<const RuntimeServices> services_;
};
}   // namespace graph
#endif
