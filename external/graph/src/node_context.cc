#include "graph/runtime/node_runner.h"

namespace graph {
namespace {
const std::string& EmptyContextValue()
{
  static const std::string value;
  return value;
}

}  // namespace

const std::string& NodeContext::workflow_id() const noexcept
{
  return EmptyContextValue();
}

const std::string& NodeContext::node_id() const noexcept
{
  return EmptyContextValue();
}

CancellationToken* NodeContext::cancellation() noexcept
{
  return nullptr;
}

MessageBus* NodeContext::message_bus() noexcept
{
  return nullptr;
}

const void* NodeContext::ResolveService(std::string_view,
                                       std::uint32_t) const noexcept
{
  return nullptr;
}

}  // namespace graph
