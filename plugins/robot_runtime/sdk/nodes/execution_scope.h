#pragma once
#include "execution_api.h"
#include "graph/runtime/node_runner.h"

#include <chrono>
#include <thread>

namespace hf_nodes {
inline const hf_execution_scope_v1* Scope(const graph::NodeContext& ctx)
{
  auto* api = static_cast<const hf_execution_scope_v1*>(
    ctx.ResolveService(HF_EXECUTION_SCOPE_SERVICE, 1));
  return api && api->struct_size == sizeof(*api) && api->abi_version == 1 &&
             api->state ?
           api :
           nullptr;
}
inline graph::Deadline ExecutionDeadline(const graph::NodeContext& ctx)
{
  auto* api = Scope(ctx);
  return api && api->deadline_ns != INT64_MAX ?
           graph::Deadline(std::chrono::nanoseconds(api->deadline_ns)) :
           graph::Deadline::max();
}
inline graph::Status Checkpoint(graph::NodeContext& ctx)
{
  const auto* api = Scope(ctx);
  for (;;) {
    if ((ctx.cancellation() && ctx.cancellation()->IsCancelled()) ||
        (api && api->state(api->context) == 2))
      return graph::Status::Error(graph::StatusCode::kCancelled,
                                  "workflow cancelled");
    if (std::chrono::steady_clock::now() >= ExecutionDeadline(ctx))
      return graph::Status::Error(graph::StatusCode::kDeadlineExceeded,
                                  "step budget exhausted");
    if (!api || api->state(api->context) != 1)
      return graph::Status::Ok();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}
}  // namespace hf_nodes
