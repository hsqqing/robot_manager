#ifndef GRAPH_RUNTIME_NODE_RUNNER_H_
#define GRAPH_RUNTIME_NODE_RUNNER_H_
#include "graph/common/status.h"
#include "graph/model/buffer.h"
#include "graph/model/event.h"
#include "graph/model/graph_spec.h"
#include "graph/model/parameter.h"
#include "graph/runtime/queue.h"
#include "graph/runtime/runtime_services.h"
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>

namespace graph {
enum class StopReason : std::uint8_t
{
  kUser,
  kCompleted,
  kFailure,
  kCancelled,
  kSafety,
  kShutdown
};
class CancellationToken;
class MessageBus;

class NodeContext
{
public:
  virtual ~NodeContext() = default;
  virtual const std::string& workflow_id() const noexcept;
  virtual const std::string& node_id() const noexcept;
  virtual CancellationToken* cancellation() noexcept;
  virtual MessageBus*        message_bus() noexcept;
  virtual const void*        ResolveService(std::string_view name,
                                            std::uint32_t    version) const noexcept;
};

class OutputEmitter
{
public:
  using PushFunction      = std::function<Status(PortId, BufferPtr)>;
  using SendEventFunction = std::function<Status(PortId, const Event&)>;

  explicit OutputEmitter(PushFunction      push       = {},
                         SendEventFunction send_event = {})
    : push_(std::move(push))
    , send_event_(std::move(send_event))
  {}

  Status Push(PortId port_id, BufferPtr buffer)
  {
    if (!push_)
      return Status::Error(StatusCode::kFailedPrecondition, "no emitter");
    if (!buffer)
      return Status::Error(StatusCode::kInvalidArgument, "null buffer");
    return push_(port_id, std::move(buffer));
  }

  Status SendEvent(PortId port_id, const Event& event)
  {
    return send_event_ ? send_event_(port_id, event)
                       : Status::Error(StatusCode::kFailedPrecondition,
                                       "no event emitter");
  }

  Status Complete(PortId port_id)
  {
    Event event;
    event.type = EventType::kEos;
    return SendEvent(port_id, event);
  }

private:
  PushFunction      push_;
  SendEventFunction send_event_;
};

// User-facing processing element. Only HandleData is required: it defines
// what the node does with an input buffer. Every other callback is optional
// and has a framework default, because the framework already owns the
// lifecycle around them: NodeRunner blocks the run loop while paused,
// cancels runs through the cancellation token, guards double stop, and
// broadcasts EOS to all output ports once every connected input has seen
// EOS (unless the node already forwarded a terminal event itself).
class Node
{
public:
  virtual ~Node() = default;

  virtual Status HandleData(PortId           input_port_id,
                            const BufferPtr& buffer,
                            NodeContext&     context,
                            OutputEmitter&   outputs) = 0;

  virtual Status Configure(const ParameterMap&) { return Status::Ok(); }

  virtual Status Prepare(NodeContext&) { return Status::Ok(); }

  virtual Status Start(NodeContext&) { return Status::Ok(); }

  virtual Status Produce(NodeContext&, OutputEmitter&)
  {
    return Status::Error(StatusCode::kFailedPrecondition,
                         "source node does not implement Produce");
  }

  virtual Status HandleEvent(PortId, const Event&, NodeContext&, OutputEmitter&)
  {
    return Status::Ok();
  }

  virtual Status Pause(PauseMode, NodeContext&) { return Status::Ok(); }

  virtual Status Resume(NodeContext&) { return Status::Ok(); }

  virtual Status Stop(StopReason, NodeContext&) { return Status::Ok(); }
};

class RuntimeContext;

class NodeRunner
{
public:
  using EmitDataFunction   = std::function<Status(PortId, BufferPtr)>;
  using SendEventFunction  = std::function<Status(PortId, const Event&)>;
  using CompletionFunction = std::function<void(const std::string&, Status)>;

  NodeRunner(NodeSpec                               node_spec,
             std::unique_ptr<Node>                  node,
             std::string                            workflow_id,
             CancellationToken*                     workflow_cancellation,
             MessageBus*                            message_bus,
             std::set<EdgeId>                       connected_edges,
             std::size_t                            input_capacity = 1024,
             bool                                   is_source      = false,
             std::shared_ptr<const RuntimeServices> services       = {});
  ~NodeRunner();
  NodeRunner(const NodeRunner&)            = delete;
  NodeRunner& operator=(const NodeRunner&) = delete;

  const std::string& node_id() const noexcept { return node_spec_.node_id; }

  const NodeSpec& spec() const noexcept { return node_spec_; }

  Status     Initialize();
  Status     StartNode();
  Status     Run(const CancellationToken& operation_cancellation,
                 EmitDataFunction         emit_data,
                 SendEventFunction        send_event,
                 CompletionFunction       completion);
  PushResult Push(QueueItem item, Deadline deadline);
  Status     Pause(PauseMode mode);
  Status     Resume();
  Status     RequestStop();
  void       SetDispatchPaused(bool paused);
  Status     Stop(StopReason reason);

private:
  Status   PublishState(const std::string& state, const Status& status);
  void     PublishRunError(const Status& status);
  bool     AllInputsReachedEos(const QueueItem& item);
  NodeSpec node_spec_;
  // Declared before node_: interfaces remain alive through node destruction.
  std::shared_ptr<const RuntimeServices> services_;
  std::unique_ptr<Node>                  node_;
  CancellationToken                      local_cancellation_;
  CancellationToken*                     workflow_cancellation_;
  MessageBus*                            message_bus_;
  std::unique_ptr<RuntimeContext>        context_;
  Queue                                  input_;
  std::mutex                             lifecycle_mutex_;
  std::mutex                             run_state_mutex_;
  std::mutex                             pause_mutex_;
  std::condition_variable                pause_changed_;
  std::set<EdgeId>                       connected_edges_;
  std::set<EdgeId>                       eos_edges_;
  bool                                   is_source_   = false;
  bool                                   initialized_ = false;
  bool                                   started_     = false;
  bool                                   paused_      = false;
  bool                                   stopped_     = false;
};
}   // namespace graph
#endif
