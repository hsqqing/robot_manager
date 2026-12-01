#include "graph/runtime/workflow_runtime.h"
#include "graph/plugin/plugin_loader.h"
#include "graph/plugin/graph_validation.h"
#include <algorithm>
#include <chrono>
#include <functional>
#include <thread>

namespace graph {
namespace {
std::int64_t SteadyNowNs()
{
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
           std::chrono::steady_clock::now().time_since_epoch())
    .count();
}

std::string StateName(WorkflowState state)
{
  switch (state) {
  case WorkflowState::kCreated: return "created";
  case WorkflowState::kPrepared: return "prepared";
  case WorkflowState::kRunning: return "running";
  case WorkflowState::kPausing: return "pausing";
  case WorkflowState::kPaused: return "paused";
  case WorkflowState::kResuming: return "resuming";
  case WorkflowState::kDraining: return "draining";
  case WorkflowState::kStopping: return "stopping";
  case WorkflowState::kCompleted: return "completed";
  case WorkflowState::kFailed: return "failed";
  case WorkflowState::kAborted: return "aborted";
  case WorkflowState::kSafeStopped: return "safe_stopped";
  case WorkflowState::kRecoveryRequired: return "recovery_required";
  }
  return "unknown";
}

}   // namespace

WorkflowInstance::WorkflowInstance(GraphSpec                     spec,
                                   std::shared_ptr<NodeRegistry> registry,
                                   std::shared_ptr<MessageBus>   message_bus,
                                   std::shared_ptr<const RuntimeServices> services)
  : spec_(std::move(spec))
  , registry_(std::move(registry))
  , message_bus_(std::move(message_bus))
  , services_(std::move(services))
{}

WorkflowInstance::~WorkflowInstance()
{
  Stop(StopReason::kShutdown);
}

PortId WorkflowInstance::ResolvePort(const std::string& node_id,
                                     const std::string& port_name,
                                     bool               output)
{
  auto&      ports    = output ? output_ports_ : input_ports_;
  const auto key      = std::make_pair(node_id, port_name);
  const auto existing = ports.find(key);
  if (existing != ports.end()) return existing->second;
  PortId next = 1;
  for (const auto& entry : ports)
    if (entry.first.first == node_id) next = std::max(next, entry.second + 1);
  ports.emplace(key, next);
  return next;
}

Status WorkflowInstance::Build()
{
  if (built_) return Status::Ok();
  plugin_loader_ = std::make_unique<PluginLoader>(*registry_);
  for (const auto& plugin_path : spec_.plugins) {
    const auto status = plugin_loader_->Load(plugin_path);
    if (!status.IsOk()) return status;
  }
  auto validated = ValidateRegisteredGraph(std::move(spec_), *registry_);
  if (!validated.ok()) return validated.status();
  spec_ = std::move(validated).value();
  // Reserve numeric port IDs from the descriptor declaration order before
  // processing edges. This keeps IDs stable when JSON edge ordering changes.
  for (const auto& node_spec : spec_.nodes) {
    const auto descriptor = registry_->Describe(node_spec.type_name);
    if (!descriptor.ok()) return descriptor.status();
    for (const auto& port : descriptor->inputs)
      ResolvePort(node_spec.node_id, port.port_id, false);
    for (const auto& port : descriptor->outputs)
      ResolvePort(node_spec.node_id, port.port_id, true);
  }
  for (std::size_t edge_index = 0; edge_index < spec_.edges.size();
       ++edge_index) {
    const auto& edge = spec_.edges[edge_index];
    const auto  source_port =
      ResolvePort(edge.source.node_id, edge.source.port_id, true);
    const auto target_port =
      ResolvePort(edge.target.node_id, edge.target.port_id, false);
    routes_[std::make_pair(edge.source.node_id, source_port)].push_back(
      {edge.target.node_id,
       target_port,
       edge_index + 1,
       std::make_shared<Queue>(edge.queue.capacity, edge.queue.backpressure)});
  }
  std::map<std::string, std::set<EdgeId>> incoming_edges;
  for (const auto& route_group : routes_)
    for (const auto& route : route_group.second)
      incoming_edges[route.target_node_id].insert(route.edge_id);
  std::set<std::string> constructed;
  while (constructed.size() < spec_.nodes.size()) {
    bool progressed = false;
    for (const auto& node_spec : spec_.nodes) {
      if (constructed.count(node_spec.node_id)) continue;
      bool dependencies_ready = true;
      for (const auto& dependency : node_spec.dependencies)
        dependencies_ready &= constructed.count(dependency.node_id) != 0;
      if (!dependencies_ready) continue;
      auto node = registry_->Create(node_spec.type_name);
      if (!node.ok()) return node.status();
      const auto descriptor = registry_->Describe(node_spec.type_name);
      if (!descriptor.ok()) return descriptor.status();
      NodeSpec effective_spec = node_spec;
      descriptors_.emplace(node_spec.node_id, descriptor.value());
      if (descriptor->inputs.empty() && !descriptor->is_source) {
        ResolvePort(node_spec.node_id, "in", false);
      }
      else {
        for (const auto& input_port : descriptor->inputs)
          ResolvePort(node_spec.node_id, input_port.port_id, false);
      }
      const auto effective_node_id = effective_spec.node_id;
      auto runner = std::make_unique<NodeRunner>(
        std::move(effective_spec),
        std::move(node).value(),
        spec_.workflow_id,
        &cancellation_,
        message_bus_.get(),
        incoming_edges[node_spec.node_id],
        1024,
        descriptor->is_source, services_);
      runners_.emplace(effective_node_id, std::move(runner));
      lifecycle_order_.push_back(node_spec.node_id);
      constructed.insert(node_spec.node_id);
      progressed = true;
    }
    if (!progressed)
      return Status::Error(StatusCode::kInvalidArgument,
                           "cannot construct dependency order");
  }
  std::size_t route_count = 0;
  for (const auto& route_group : routes_)
    route_count += route_group.second.size();
  scheduler_ = std::make_unique<Scheduler>(
    std::max<std::size_t>(1,
                          runners_.size() + route_count +
                            (spec_.completion.idle_timeout.count() > 0)));
  built_ = true;
  return Status::Ok();
}

void WorkflowInstance::TransitionTo(WorkflowState state, const Status& status)
{
  state_.store(state);
  if (!status.IsOk()) terminal_status_ = status;
  Message message;
  message.type =
    state == WorkflowState::kCompleted
      ? MessageType::kEos
      : (!status.IsOk() ? MessageType::kError : MessageType::kStateChanged);
  message.topic    = "workflow/state";
  message.graph_id = spec_.workflow_id;
  message.attributes.emplace("state", StateName(state));
  message.attributes.emplace("status_code",
                             static_cast<std::int64_t>(status.Code()));
  message.attributes.emplace("message", status.Message());
  message.status = status;
  message_bus_->Publish(message);
  state_changed_.notify_all();
}

void WorkflowInstance::CancelOperationsLocked()
{
  cancellation_.Cancel();
  for (auto& runner : runners_) runner.second->RequestStop();
  for (auto& operation : operations_) operation.Cancel();
}

void WorkflowInstance::OperationFailed(Status status)
{
  if (status.IsOk() || status.Code() == StatusCode::kCancelled ||
      status.Code() == StatusCode::kClosed)
    return;
  std::lock_guard<std::mutex> lock(mutex_);
  const auto current = state_.load();
  if (current == WorkflowState::kCompleted ||
      current == WorkflowState::kFailed || current == WorkflowState::kAborted ||
      current == WorkflowState::kSafeStopped ||
      current == WorkflowState::kRecoveryRequired)
    return;
  TransitionTo(WorkflowState::kFailed, status);
  CancelOperationsLocked();
}

Status WorkflowInstance::Start()
{
  std::lock_guard<std::mutex> control_lock(control_mutex_);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_.load() != WorkflowState::kCreated)
      return Status::Error(StatusCode::kFailedPrecondition,
                           "workflow is not in Created state");
    auto status = Build();
    if (!status.IsOk()) {
      TransitionTo(WorkflowState::kFailed, status);
      CancelOperationsLocked();
      return status;
    }
  }
  // Initialize runs Configure/Prepare callbacks, which take
  // lifecycle_mutex_; it must not run under mutex_ or a node emitting an
  // event from its handler could deadlock against this thread.
  for (const auto& node_id : lifecycle_order_) {
    const auto status = runners_.at(node_id)->Initialize();
    if (!status.IsOk()) {
      std::lock_guard<std::mutex> lock(mutex_);
      TransitionTo(WorkflowState::kFailed, status);
      CancelOperationsLocked();
      return status;
    }
  }
  std::vector<std::string> eligible;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    TransitionTo(WorkflowState::kPrepared);
    last_activity_ns_.store(SteadyNowNs());
  const auto weak_workflow = weak_from_this();
  if (spec_.completion.idle_timeout.count() > 0) {
    operations_.push_back(scheduler_->Submit(
      spec_.workflow_id + "/idle-monitor",
      spec_.revision,
      [weak_workflow](const CancellationToken& token) {
        for (;;) {
          if (token.IsCancelled()) return Status::Ok();
          const auto workflow = weak_workflow.lock();
          if (!workflow) return Status::Ok();
          const auto idle_ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(
              workflow->spec_.completion.idle_timeout)
              .count();
          if (SteadyNowNs() - workflow->last_activity_ns_.load() >= idle_ns) {
            std::lock_guard<std::mutex> lock(workflow->mutex_);
            if (workflow->state_.load() == WorkflowState::kRunning ||
                workflow->state_.load() == WorkflowState::kPaused) {
              workflow->TransitionTo(WorkflowState::kCompleted);
              workflow->CancelOperationsLocked();
            }
            return Status::Ok();
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
      }));
  }
  for (const auto& route_group : routes_) {
    for (const auto& route : route_group.second) {
      operations_.push_back(scheduler_->Submit(
        spec_.workflow_id + "/edge/" + std::to_string(route.edge_id),
        spec_.revision,
        [weak_workflow, route](const CancellationToken& token) {
          for (;;) {
            auto input = route.queue->Read(
              std::chrono::steady_clock::now() + std::chrono::milliseconds(100),
              token);
            if (!input.ok()) {
              if (input.status().Code() == StatusCode::kDeadlineExceeded)
                continue;
              if (input.status().Code() == StatusCode::kClosed ||
                  input.status().Code() == StatusCode::kCancelled) {
                route.queue->Close(input.status());
                return Status::Ok();
              }
              route.queue->Close(input.status());
              if (auto workflow = weak_workflow.lock())
                workflow->OperationFailed(input.status());
              return input.status();
            }
            auto workflow = weak_workflow.lock();
            if (!workflow)
              return Status::Error(StatusCode::kCancelled,
                                   "workflow was destroyed");
            const bool closed =
              std::holds_alternative<Event>(input->payload) &&
              IsTerminalEvent(std::get<Event>(input->payload));
            const auto pushed = workflow->runners_.at(route.target_node_id)
                                  ->Push(std::move(input).value(),
                                         std::chrono::steady_clock::now() +
                                           std::chrono::seconds(5));
            if (pushed.disposition != PushDisposition::kAccepted) {
              route.queue->Close(pushed.status);
              workflow->OperationFailed(pushed.status);
              return pushed.status;
            }
            if (closed) {
              route.queue->Close();
              return Status::Ok();
            }
          }
        }));
    }
  }
    eligible = CollectEligibleNodesLocked();
    TransitionTo(WorkflowState::kRunning);
  }
  const auto start_status = StartNodes(eligible);
  if (!start_status.IsOk()) return start_status;
  return Status::Ok();
}

bool WorkflowInstance::DependenciesSatisfiedLocked(
  const std::string& node_id) const
{
  const auto spec =
    std::find_if(spec_.nodes.begin(), spec_.nodes.end(), [&](const auto& item) {
      return item.node_id == node_id;
    });
  if (spec == spec_.nodes.end()) return false;
  for (const auto& dependency : spec->dependencies) {
    if (dependency.condition == DependencyCondition::kStarted) {
      if (!started_nodes_.count(dependency.node_id)) return false;
    }
    else if (!completed_nodes_.count(dependency.node_id)) {
      return false;
    }
  }
  return true;
}

std::vector<std::string> WorkflowInstance::CollectEligibleNodesLocked() const
{
  std::vector<std::string> eligible;
  const auto                current_state = state_.load();
  if (current_state != WorkflowState::kPrepared &&
      current_state != WorkflowState::kRunning &&
      current_state != WorkflowState::kPaused)
    return eligible;
  for (const auto& node_id : lifecycle_order_) {
    if (started_nodes_.count(node_id) || !DependenciesSatisfiedLocked(node_id))
      continue;
    eligible.push_back(node_id);
  }
  return eligible;
}

Status WorkflowInstance::StartNodes(const std::vector<std::string>& node_ids)
{
  for (const auto& node_id : node_ids) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      const auto                  current = state_.load();
      if (current != WorkflowState::kPrepared &&
          current != WorkflowState::kRunning &&
          current != WorkflowState::kPaused)
        return Status::Ok();
      if (started_nodes_.count(node_id) ||
          !DependenciesSatisfiedLocked(node_id))
        continue;
      // Reserve the node before running its Start callback so concurrent
      // completion callbacks cannot start it twice.
      started_nodes_.insert(node_id);
    }
    const auto status = runners_.at(node_id)->StartNode();
    if (!status.IsOk()) {
      std::lock_guard<std::mutex> lock(mutex_);
      started_nodes_.erase(node_id);
      const auto current = state_.load();
      if (current != WorkflowState::kCompleted &&
          current != WorkflowState::kFailed &&
          current != WorkflowState::kAborted &&
          current != WorkflowState::kSafeStopped &&
          current != WorkflowState::kRecoveryRequired) {
        TransitionTo(WorkflowState::kFailed, status);
        CancelOperationsLocked();
      }
      return status;
    }
    const auto submit_status = SubmitNode(node_id);
    if (!submit_status.IsOk()) return submit_status;
  }
  return Status::Ok();
}

Status WorkflowInstance::SubmitNode(const std::string& node_id)
{
  auto*      runner        = runners_.at(node_id).get();
  const auto weak_workflow = weak_from_this();
  auto       handle        = scheduler_->Submit(
    spec_.workflow_id + "/" + node_id,
    spec_.revision,
    [weak_workflow, runner, node_id](const CancellationToken& token) {
      const auto workflow = weak_workflow.lock();
      if (!workflow)
        return Status::Error(StatusCode::kCancelled, "workflow was destroyed");
      return runner->Run(
        token,
        [weak_workflow, node_id](PortId port_id, BufferPtr buffer) {
          const auto instance = weak_workflow.lock();
          return instance
                   ? instance->EmitData(node_id, port_id, std::move(buffer))
                   : Status::Error(StatusCode::kCancelled,
                                   "workflow was destroyed");
        },
        [weak_workflow, node_id](PortId port_id, const Event& event) {
          const auto instance = weak_workflow.lock();
          return instance ? instance->EmitEvent(node_id, port_id, event)
                          : Status::Error(StatusCode::kCancelled,
                                          "workflow was destroyed");
        },
        [weak_workflow](const std::string& completed_node, Status result) {
          if (const auto instance = weak_workflow.lock())
            instance->RunnerCompleted(completed_node, std::move(result));
        });
    });
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto                  current = state_.load();
    if (current == WorkflowState::kCompleted ||
        current == WorkflowState::kFailed ||
        current == WorkflowState::kAborted ||
        current == WorkflowState::kSafeStopped ||
        current == WorkflowState::kRecoveryRequired ||
        current == WorkflowState::kStopping ||
        current == WorkflowState::kDraining) {
      // The workflow stopped between submission and bookkeeping; Stop() may
      // already be iterating operations_, so cancel instead of storing.
      handle.Cancel();
      return Status::Ok();
    }
    operations_.push_back(std::move(handle));
  }
  return Status::Ok();
}

Status WorkflowInstance::EmitData(const std::string& source_node_id,
                                  PortId             source_port_id,
                                  BufferPtr          buffer)
{
  last_activity_ns_.store(SteadyNowNs());
  const auto iterator = routes_.find({source_node_id, source_port_id});
  if (iterator == routes_.end()) return Status::Ok();
  for (const auto& route : iterator->second) {
    QueueItem item;
    item.input_port_id = route.target_port_id;
    item.edge_id       = route.edge_id;
    item.payload       = buffer;
    const auto result  = route.queue->Push(
      std::move(item),
      std::chrono::steady_clock::now() + std::chrono::seconds(5),
      cancellation_);
    if (result.disposition == PushDisposition::kDropped) continue;
    if (result.disposition != PushDisposition::kAccepted) return result.status;
  }
  return Status::Ok();
}

Status WorkflowInstance::EmitEvent(const std::string& source_node_id,
                                   PortId             source_port_id,
                                   const Event&       close_event)
{
  const bool       terminal_event = IsTerminalEvent(close_event);
  for (const auto& route_entry : routes_) {
    if (route_entry.first.first != source_node_id) continue;
    if (source_port_id != kInvalidPortId &&
        route_entry.first.second != source_port_id)
      continue;
    for (const auto& route : route_entry.second) {
      QueueItem item;
      item.input_port_id = route.target_port_id;
      item.edge_id       = route.edge_id;
      item.payload       = close_event;
      const auto result  = route.queue->Push(
        std::move(item),
        std::chrono::steady_clock::now() + std::chrono::seconds(5),
        cancellation_);
      if (result.disposition != PushDisposition::kAccepted)
        return result.status;
    }
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& port : output_ports_) {
      if (!terminal_event || port.first.first != source_node_id) continue;
      // kInvalidPortId is the documented broadcast marker. It must also
      // close outputs that are currently unconnected; completion conditions
      // are allowed to observe terminal ports independently of routing.
      const bool selected =
        source_port_id == kInvalidPortId
          ? true
          : port.second == source_port_id;
      if (selected)
        closed_terminal_ports_.insert(source_node_id + "." + port.first.second);
    }
    if (terminal_event) EvaluateCompletionLocked();
  }
  return Status::Ok();
}

void WorkflowInstance::EvaluateCompletionLocked()
{
  bool complete = spec_.completion.op == CompletionOperator::kAll;
  for (const auto& condition : spec_.completion.conditions) {
    bool satisfied = false;
    switch (condition.kind) {
    case CompletionKind::kAllRequiredEndOfStream:
      satisfied = std::all_of(condition.terminal_ports.begin(),
                              condition.terminal_ports.end(),
                              [this](const auto& port) {
                                return closed_terminal_ports_.count(port) != 0;
                              });
      break;
    case CompletionKind::kAnyEndOfStream:
      satisfied = std::any_of(condition.terminal_ports.begin(),
                              condition.terminal_ports.end(),
                              [this](const auto& port) {
                                return closed_terminal_ports_.count(port) != 0;
                              });
      break;
    case CompletionKind::kTaskVerified:
      satisfied = std::all_of(condition.task_ids.begin(),
                              condition.task_ids.end(),
                              [this](const auto& node_id) {
                                return completed_nodes_.count(node_id) != 0;
                              });
      break;
    case CompletionKind::kOperatorAcknowledged:
      satisfied = received_signals_.count("operator_acknowledged") != 0;
      break;
    case CompletionKind::kExplicit:
      satisfied = received_signals_.count(condition.signal_name) != 0;
      break;
    }
    if (spec_.completion.op == CompletionOperator::kAll)
      complete &= satisfied;
    else
      complete |= satisfied;
  }
  if (complete && state_.load() != WorkflowState::kCompleted) {
    TransitionTo(WorkflowState::kCompleted);
    CancelOperationsLocked();
  }
}

void WorkflowInstance::RunnerCompleted(const std::string& node_id,
                                       Status             status)
{
  std::vector<std::string> eligible;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto before = state_.load();
    if (before == WorkflowState::kCompleted || before == WorkflowState::kFailed ||
        before == WorkflowState::kAborted || before == WorkflowState::kSafeStopped ||
        before == WorkflowState::kRecoveryRequired || before == WorkflowState::kStopping)
      return;
    if (!status.IsOk() && status.Code() != StatusCode::kCancelled) {
      TransitionTo(WorkflowState::kFailed, status);
      CancelOperationsLocked();
      return;
    }
    // Cancellation is a stop signal, not successful task verification.  In
    // particular, do not let a user Stop() race turn a cancelled node into a
    // completion condition while the workflow is stopping.
    if (status.Code() == StatusCode::kCancelled) {
      TransitionTo(WorkflowState::kAborted, status);
      CancelOperationsLocked();
      return;
    }
    completed_nodes_.insert(node_id);
    const auto current = state_.load();
    if (current != WorkflowState::kPrepared &&
        current != WorkflowState::kRunning && current != WorkflowState::kPaused)
      return;
    EvaluateCompletionLocked();
    const auto after = state_.load();
    if (after != WorkflowState::kPrepared && after != WorkflowState::kRunning &&
        after != WorkflowState::kPaused)
      return;
    eligible = CollectEligibleNodesLocked();
  }
  // StartNode runs the node's Start callback under lifecycle_mutex_; it must
  // stay outside mutex_ to preserve the lock order against EmitEvent.
  if (!StartNodes(eligible).IsOk()) return;
}

PushResult WorkflowInstance::Enqueue(const std::string& node_id,
                                     QueueItem          item,
                                     Deadline           deadline)
{
  const auto iterator = runners_.find(node_id);
  if (iterator == runners_.end())
    return {PushDisposition::kClosed,
            Status::Error(StatusCode::kNotFound,
                          "runtime node not found: " + node_id)};
  // kPausing/kResuming are transient command states: the queues behave
  // identically to kRunning/kPaused, so a producer racing a Pause must not
  // lose buffers to the transition window.
  const auto current = state_.load();
  if (current != WorkflowState::kRunning && current != WorkflowState::kPaused &&
      current != WorkflowState::kPausing && current != WorkflowState::kResuming)
    return {PushDisposition::kClosed,
            Status::Error(StatusCode::kFailedPrecondition,
                          "workflow is not running")};
  last_activity_ns_.store(SteadyNowNs());
  return iterator->second->Push(std::move(item), deadline);
}

PushResult WorkflowInstance::PushBuffer(const std::string& node_id,
                                        const std::string& input_port,
                                        BufferPtr          buffer,
                                        Deadline           deadline)
{
  if (!buffer)
    return {
      PushDisposition::kClosed,
      Status::Error(StatusCode::kInvalidArgument, "cannot push a null buffer")};
  PortId numeric_port;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto                  key      = std::make_pair(node_id, input_port);
    const auto                  iterator = input_ports_.find(key);
    if (iterator != input_ports_.end()) {
      numeric_port = iterator->second;
    }
    else {
      return {PushDisposition::kClosed,
              Status::Error(StatusCode::kNotFound,
                            "input port is not declared: " + input_port)};
    }
  }
  QueueItem item;
  item.input_port_id = numeric_port;
  item.payload       = std::move(buffer);
  return Enqueue(node_id, std::move(item), deadline);
}

PushResult WorkflowInstance::SendEvent(const std::string& node_id,
                                       const std::string& input_port,
                                       Event              event,
                                       Deadline           deadline)
{
  const auto validation_status = ValidateEvent(event);
  if (!validation_status.IsOk())
    return {PushDisposition::kClosed, validation_status};
  PortId numeric_port;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto iterator = input_ports_.find({node_id, input_port});
    if (iterator == input_ports_.end())
      return {PushDisposition::kClosed,
              Status::Error(StatusCode::kNotFound,
                            "input port is not declared: " + input_port)};
    numeric_port = iterator->second;
  }
  QueueItem item;
  item.input_port_id = numeric_port;
  item.payload       = std::move(event);
  return Enqueue(node_id, std::move(item), deadline);
}

Status WorkflowInstance::Pause(PauseMode mode)
{
  std::lock_guard<std::mutex> control_lock(control_mutex_);
  std::vector<std::string>    nodes;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_.load() != WorkflowState::kRunning)
      return Status::Error(StatusCode::kFailedPrecondition,
                           "workflow is not running");
    // Check support before changing state. An empty list means the descriptor
    // does not restrict the accepted pause modes.
    for (const auto& node_id : started_nodes_) {
      const auto descriptor = descriptors_.find(node_id);
      if (descriptor == descriptors_.end()) continue;
      const auto& supported = descriptor->second.supported_pause_modes;
      if (!supported.empty() &&
          std::find(supported.begin(), supported.end(), mode) ==
            supported.end())
        return Status::Error(StatusCode::kFailedPrecondition,
                             "node does not support requested pause mode: " +
                               node_id);
    }
    nodes.assign(started_nodes_.begin(), started_nodes_.end());
    TransitionTo(WorkflowState::kPausing);
  }
  for (const auto& node_id : nodes) {
    const auto status = runners_.at(node_id)->Pause(mode);
    if (!status.IsOk()) {
      std::lock_guard<std::mutex> lock(mutex_);
      if (state_.load() == WorkflowState::kPausing) {
        TransitionTo(WorkflowState::kFailed, status);
        CancelOperationsLocked();
      }
      return status;
    }
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_.load() == WorkflowState::kPausing) {
      TransitionTo(WorkflowState::kPaused);
      EvaluateCompletionLocked();
    }
  }
  return Status::Ok();
}

Status WorkflowInstance::Resume()
{
  std::lock_guard<std::mutex> control_lock(control_mutex_);
  std::vector<std::string>    nodes;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_.load() != WorkflowState::kPaused)
      return Status::Error(StatusCode::kFailedPrecondition,
                           "workflow is not paused");
    nodes.assign(started_nodes_.begin(), started_nodes_.end());
    TransitionTo(WorkflowState::kResuming);
  }
  for (const auto& node_id : nodes) {
    const auto status = runners_.at(node_id)->Resume();
    if (!status.IsOk()) {
      std::lock_guard<std::mutex> lock(mutex_);
      if (state_.load() == WorkflowState::kResuming) {
        TransitionTo(WorkflowState::kFailed, status);
        CancelOperationsLocked();
      }
      return status;
    }
  }
  std::vector<std::string> eligible;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_.load() == WorkflowState::kResuming) {
      TransitionTo(WorkflowState::kRunning);
      eligible = CollectEligibleNodesLocked();
    }
  }
  const auto start_status = StartNodes(eligible);
  if (!start_status.IsOk()) return start_status;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_.load() == WorkflowState::kRunning) EvaluateCompletionLocked();
  }
  return Status::Ok();
}

Status WorkflowInstance::Signal(const std::string& signal_name)
{
  if (signal_name.empty())
    return Status::Error(StatusCode::kInvalidArgument,
                         "signal name is required");
  std::lock_guard<std::mutex> lock(mutex_);
  // Reject signals outside a live workflow: accepting one while kCreated
  // could complete a workflow that Start is still initializing.
  const auto current = state_.load();
  if (current != WorkflowState::kPrepared &&
      current != WorkflowState::kRunning && current != WorkflowState::kPaused)
    return Status::Error(StatusCode::kFailedPrecondition,
                         "workflow is not running");
  received_signals_.insert(signal_name);
  EvaluateCompletionLocked();
  return Status::Ok();
}

Status WorkflowInstance::Wait(Deadline deadline)
{
  std::unique_lock<std::mutex> lock(mutex_);
  if (!state_changed_.wait_until(lock, deadline, [this] {
        const auto current = state_.load();
        return current == WorkflowState::kCompleted ||
               current == WorkflowState::kFailed ||
               current == WorkflowState::kAborted ||
               current == WorkflowState::kSafeStopped ||
               current == WorkflowState::kRecoveryRequired;
      }))
    return Status::Error(StatusCode::kDeadlineExceeded,
                         "workflow wait deadline",
                         FailureClass::kRetryable);
  return terminal_status_;
}

Status WorkflowInstance::SetDispatchPaused(bool paused)
{
  std::lock_guard<std::mutex> control_lock(control_mutex_);
  std::vector<std::string> eligible;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ != WorkflowState::kRunning && state_ != WorkflowState::kPaused)
      return Status::Error(StatusCode::kFailedPrecondition, "workflow is not live");
    for (auto& runner : runners_) runner.second->SetDispatchPaused(paused);
    TransitionTo(paused ? WorkflowState::kPaused : WorkflowState::kRunning);
    if (!paused) eligible = CollectEligibleNodesLocked();
  }
  return StartNodes(eligible);
}

void WorkflowInstance::RequestCancel(const std::string& reason)
{
  std::lock_guard<std::mutex> lock(mutex_);
  const auto current = state_.load();
  if (current == WorkflowState::kCompleted || current == WorkflowState::kFailed ||
      current == WorkflowState::kAborted || current == WorkflowState::kSafeStopped ||
      current == WorkflowState::kRecoveryRequired) return;
  TransitionTo(WorkflowState::kAborted,
    Status::Error(StatusCode::kCancelled, reason));
  CancelOperationsLocked();
}

Status WorkflowInstance::Stop(StopReason reason)
{
  std::lock_guard<std::mutex> control_lock(control_mutex_);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (cleaned_up_) return terminal_status_;
    if (!built_) {
      cleaned_up_ = true;
      return terminal_status_;
    }
    if (state_.load() != WorkflowState::kCompleted &&
        state_.load() != WorkflowState::kFailed)
      TransitionTo(WorkflowState::kStopping);
    CancelOperationsLocked();
  }
  const auto cleanup_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  for (const auto& operation : operations_)
    operation.Wait(cleanup_deadline);
  scheduler_->Shutdown();
  Status stop_status = Status::Ok();
  for (auto iterator = lifecycle_order_.rbegin();
       iterator != lifecycle_order_.rend();
       ++iterator) {
    const auto status = runners_.at(*iterator)->Stop(reason);
    if (!status.IsOk() && stop_status.IsOk()) stop_status = status;
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    cleaned_up_ = true;
    if (!stop_status.IsOk()) {
      stop_status = Status::Error(StatusCode::kRecoveryRequired,
        "cleanup failed: " + stop_status.Message(), FailureClass::kNonRetryable,
        {{"execution_code", std::to_string(int(terminal_status_.Code()))},
         {"execution_error", terminal_status_.Message()},
         {"cleanup_code", std::to_string(int(stop_status.Code()))}});
      TransitionTo(WorkflowState::kRecoveryRequired, stop_status);
    }
    else if (state_.load() != WorkflowState::kCompleted &&
             state_.load() != WorkflowState::kFailed)
      TransitionTo(reason == StopReason::kSafety ? WorkflowState::kSafeStopped
                   : reason == StopReason::kCompleted
                     ? WorkflowState::kCompleted
                     : WorkflowState::kAborted);
  }
  return stop_status.IsOk() ? terminal_status_ : stop_status;
}

GraphController::GraphController()
  : registry_(std::make_shared<NodeRegistry>())
  , message_bus_(std::make_shared<MessageBus>())
{}

GraphController::GraphController(NodeRegistry& registry)
  : registry_(std::shared_ptr<NodeRegistry>(&registry, [](NodeRegistry*) {}))
  , message_bus_(std::make_shared<MessageBus>())
{}

GraphController::GraphController(NodeRegistry& registry,
                                 MessageBus&   message_bus,
                                 std::shared_ptr<const RuntimeServices> services)
  : registry_(std::shared_ptr<NodeRegistry>(&registry, [](NodeRegistry*) {}))
  , message_bus_(std::shared_ptr<MessageBus>(&message_bus, [](MessageBus*) {}))
  , services_(std::move(services))
{}

StatusOr<std::shared_ptr<WorkflowInstance>> GraphController::Create(
  GraphSpec spec) const
{
  const auto validation_status = ValidateGraphSpec(spec);
  if (!validation_status.IsOk()) return validation_status;
  auto workflow = std::shared_ptr<WorkflowInstance>(
    new WorkflowInstance(std::move(spec), registry_, message_bus_, services_));
  const auto build_status = workflow->Build();
  if (!build_status.IsOk()) return build_status;
  return workflow;
}
}   // namespace graph
