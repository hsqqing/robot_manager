#ifndef GRAPH_RUNTIME_WORKFLOW_RUNTIME_H_
#define GRAPH_RUNTIME_WORKFLOW_RUNTIME_H_

#include "graph/common/status_or.h"
#include "graph/model/graph_spec.h"
#include "graph/plugin/node_registry.h"
#include "graph/runtime/node_runner.h"
#include "graph/runtime/scheduler.h"
#include "graph/transport/message_bus.h"
#include <atomic>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace graph {
class PluginLoader;

enum class WorkflowState : std::uint8_t
{
  kCreated,
  kPrepared,
  kRunning,
  kPausing,
  kPaused,
  kResuming,
  kDraining,
  kStopping,
  kCompleted,
  kFailed,
  kAborted,
  kSafeStopped,
  kRecoveryRequired
};

class WorkflowInstance : public std::enable_shared_from_this<WorkflowInstance>
{
public:
  ~WorkflowInstance();
  WorkflowInstance(const WorkflowInstance&)            = delete;
  WorkflowInstance& operator=(const WorkflowInstance&) = delete;

  WorkflowState state() const noexcept { return state_.load(); }

  const GraphSpec& spec() const noexcept { return spec_; }

  MessageBus& message_bus() noexcept { return *message_bus_; }

  Status Start();
  Status Pause(PauseMode mode = PauseMode::kQuiesce);
  Status Resume();
  // Non-blocking control signal; the execution owner subsequently calls Stop
  // to join callbacks and clean up. Safe from event/monitor threads.
  void RequestCancel(const std::string& reason);
  // Suspend dispatch without waiting for in-flight callbacks or invoking node
  // Pause. The application coordinates any device hold through a separate path.
  Status     SetDispatchPaused(bool paused);
  Status     Stop(StopReason reason = StopReason::kUser);
  PushResult PushBuffer(const std::string& node_id,
                        const std::string& input_port,
                        BufferPtr          buffer,
                        Deadline           deadline);
  PushResult SendEvent(const std::string& node_id,
                       const std::string& input_port,
                       Event              event,
                       Deadline           deadline);
  Status     Signal(const std::string& signal_name);
  Status     Wait(Deadline deadline);

private:
  friend class GraphController;

  struct Route
  {
    std::string            target_node_id;
    PortId                 target_port_id = kInvalidPortId;
    EdgeId                 edge_id        = kInvalidEdgeId;
    std::shared_ptr<Queue> queue;
  };

  WorkflowInstance(GraphSpec                              spec,
                   std::shared_ptr<NodeRegistry>          registry,
                   std::shared_ptr<MessageBus>            message_bus,
                   std::shared_ptr<const RuntimeServices> services);
  Status Build();
  Status EmitData(const std::string& source_node_id,
                  PortId             source_port_id,
                  BufferPtr          buffer);
  Status EmitEvent(const std::string& source_node_id,
                   PortId             source_port_id,
                   const Event&       event);
  void   RunnerCompleted(const std::string& node_id, Status status);
  void   OperationFailed(Status status);
  void   CancelOperationsLocked();
  void   EvaluateCompletionLocked();
  bool   DependenciesSatisfiedLocked(const std::string& node_id) const;
  // Lock-order contract: node callbacks run while NodeRunner holds
  // lifecycle_mutex_ and may call back into EmitData/EmitEvent, which take
  // mutex_. No runner lifecycle callback (Initialize/StartNode/Stop) may
  // therefore run while mutex_ is held. Collect*/Submit* methods split each
  // transition into an inspection phase under mutex_ and an execution phase
  // without it.
  std::vector<std::string> CollectEligibleNodesLocked() const;
  Status                   StartNodes(const std::vector<std::string>& node_ids);
  Status                   SubmitNode(const std::string& node_id);
  PushResult               Enqueue(const std::string& node_id,
                                   QueueItem          item,
                                   Deadline           deadline);
  void   TransitionTo(WorkflowState state, const Status& status = Status::Ok());
  PortId ResolvePort(const std::string& node_id,
                     const std::string& port_name,
                     bool               output);

  GraphSpec                                          spec_;
  std::shared_ptr<NodeRegistry>                      registry_;
  std::shared_ptr<MessageBus>                        message_bus_;
  std::shared_ptr<const RuntimeServices>             services_;
  std::unique_ptr<PluginLoader>                      plugin_loader_;
  std::unique_ptr<Scheduler>                         scheduler_;
  CancellationToken                                  cancellation_;
  std::map<std::string, std::unique_ptr<NodeRunner>> runners_;
  // Retained for validating completion references and runtime controls
  // against each node type's declared contract.
  std::map<std::string, NodeDescriptor>                        descriptors_;
  std::map<std::pair<std::string, PortId>, std::vector<Route>> routes_;
  std::map<std::pair<std::string, std::string>, PortId>        input_ports_;
  std::map<std::pair<std::string, std::string>, PortId>        output_ports_;
  std::vector<OperationHandle>                                 operations_;
  std::vector<std::string>                                     lifecycle_order_;
  std::set<std::string>                                        completed_nodes_;
  std::set<std::string>                                        started_nodes_;
  std::set<std::string>      received_signals_;
  std::set<std::string>      closed_terminal_ports_;
  std::atomic<std::int64_t>  last_activity_ns_{0};
  std::atomic<WorkflowState> state_{WorkflowState::kCreated};
  // Serializes public lifecycle commands while allowing node callbacks to
  // acquire mutex_ through EmitData/EmitEvent without a lock-order cycle.
  std::mutex              control_mutex_;
  std::mutex              mutex_;
  std::condition_variable state_changed_;
  Status                  terminal_status_ = Status::Ok();
  bool                    built_           = false;
  bool                    cleaned_up_      = false;
};

class GraphController
{
public:
  GraphController();
  explicit GraphController(NodeRegistry& registry);
  GraphController(NodeRegistry&                          registry,
                  MessageBus&                            message_bus,
                  std::shared_ptr<const RuntimeServices> services = {});

  NodeRegistry& registry() noexcept { return *registry_; }

  MessageBus& message_bus() noexcept { return *message_bus_; }

  StatusOr<std::shared_ptr<WorkflowInstance>> Create(GraphSpec spec) const;

private:
  std::shared_ptr<NodeRegistry>          registry_;
  std::shared_ptr<MessageBus>            message_bus_;
  std::shared_ptr<const RuntimeServices> services_;
};
}   // namespace graph
#endif
