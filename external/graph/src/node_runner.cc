#include "graph/runtime/node_runner.h"
#include "graph/runtime/runtime_context.h"
#include "graph/transport/message_bus.h"
#include <algorithm>
#include <chrono>
#include <exception>
#include <unordered_set>

namespace graph {
namespace {
// A scheduler thread may execute nested callbacks, and a future runtime may
// run multiple operations for one runner. Keep a per-thread set so Stop()
// can identify any active invocation without global locking or races.
thread_local std::unordered_set<NodeRunner*> g_running_runners;

Status CallbackException(const char* phase, const std::exception& exception)
{
  return Status::Error(StatusCode::kInternal,
                       std::string("node ") + phase + " threw: " +
                         exception.what());
}

Status UnknownCallbackException(const char* phase)
{
  return Status::Error(StatusCode::kInternal,
                       std::string("node ") + phase +
                         " threw an unknown exception");
}
}   // namespace

NodeRunner::NodeRunner(NodeSpec              node_spec,
                       std::unique_ptr<Node> node,
                       std::string           workflow_id,
                       CancellationToken*    workflow_cancellation,
                       MessageBus*           message_bus,
                       std::set<EdgeId>      connected_edges,
                       std::size_t           input_capacity,
                       bool                  is_source,
                       std::shared_ptr<const RuntimeServices> services)
  : node_spec_(std::move(node_spec))
  , services_(std::move(services))
  , node_(std::move(node))
  , workflow_cancellation_(workflow_cancellation)
  , message_bus_(message_bus)
  , context_(std::make_unique<RuntimeContext>(std::move(workflow_id),
                                              node_spec_.node_id,
                                              &local_cancellation_,
                                              message_bus, services_))
  , input_(input_capacity, Backpressure::kBlock)
  , connected_edges_(std::move(connected_edges))
  , is_source_(is_source)
{}

NodeRunner::~NodeRunner()
{
  RequestStop();
  if (started_ && !stopped_) Stop(StopReason::kShutdown);
}

Status NodeRunner::PublishState(const std::string& state, const Status& status)
{
  if (!message_bus_) return Status::Ok();
  Message message;
  message.type     = !status.IsOk()
                       ? MessageType::kError
                       : (state == "running"   ? MessageType::kNodeStarted
                          : state == "stopped" ? MessageType::kNodeStopped
                                               : MessageType::kStateChanged);
  message.topic    = "node/state";
  message.graph_id = context_->workflow_id();
  message.node_id  = node_spec_.node_id;
  message.attributes.emplace("node_id", node_spec_.node_id);
  message.attributes.emplace("state", state);
  message.attributes.emplace("status_code",
                             static_cast<std::int64_t>(status.Code()));
  message.attributes.emplace("message", status.Message());
  message.status = status;
  return message_bus_->Publish(message);
}

void NodeRunner::PublishRunError(const Status& status)
{
  Message message;
  message.type     = MessageType::kError;
  message.topic    = "node/error";
  message.graph_id = context_->workflow_id();
  message.node_id  = node_spec_.node_id;
  message.status   = status;
  if (message_bus_) message_bus_->Publish(message);
}

Status NodeRunner::Initialize()
{
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  if (!node_)
    return Status::Error(StatusCode::kFailedPrecondition,
                         "node instance is missing");
  if (initialized_) return Status::Ok();
  Status status;
  try {
    status = node_->Configure(node_spec_.parameters);
  }
  catch (const std::exception& exception) {
    status = CallbackException("configure", exception);
  }
  catch (...) {
    status = UnknownCallbackException("configure");
  }
  if (!status.IsOk()) {
    PublishState("configure_failed", status);
    return status;
  }
  try {
    status = node_->Prepare(*context_);
  }
  catch (const std::exception& exception) {
    status = CallbackException("prepare", exception);
  }
  catch (...) {
    status = UnknownCallbackException("prepare");
  }
  if (!status.IsOk()) {
    PublishState("prepare_failed", status);
    return status;
  }
  initialized_ = true;
  PublishState("prepared", Status::Ok());
  return Status::Ok();
}

Status NodeRunner::StartNode()
{
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  if (stopped_)
    return Status::Error(StatusCode::kFailedPrecondition,
                         "node has already been stopped");
  if (!initialized_)
    return Status::Error(StatusCode::kFailedPrecondition,
                         "node is not prepared");
  if (started_) return Status::Ok();
  Status status;
  try {
    status = node_->Start(*context_);
  }
  catch (const std::exception& exception) {
    status = CallbackException("start", exception);
  }
  catch (...) {
    status = UnknownCallbackException("start");
  }
  if (!status.IsOk()) {
    PublishState("start_failed", status);
    return status;
  }
  started_ = true;
  PublishState("running", Status::Ok());
  return Status::Ok();
}

bool NodeRunner::AllInputsReachedEos(const QueueItem& item)
{
  std::lock_guard<std::mutex> lock(run_state_mutex_);
  if (connected_edges_.empty()) {
    return true;
  }
  if (item.edge_id != kInvalidEdgeId && connected_edges_.count(item.edge_id))
    eos_edges_.insert(item.edge_id);
  return eos_edges_.size() == connected_edges_.size();
}

Status NodeRunner::Run(const CancellationToken& operation_cancellation,
                       EmitDataFunction         emit_data,
                       SendEventFunction        send_event,
                       CompletionFunction       completion)
{
  g_running_runners.insert(this);
  struct RunningGuard {
    NodeRunner* runner;
    ~RunningGuard() { g_running_runners.erase(runner); }
  } running_guard{this};
  std::set<PortId> terminal_event_ports;
  OutputEmitter outputs(
    std::move(emit_data),
    [&send_event, &terminal_event_ports](PortId port_id, const Event& event) {
      if (IsTerminalEvent(event)) {
        if (port_id == kInvalidPortId) terminal_event_ports.insert(kInvalidPortId);
        else terminal_event_ports.insert(port_id);
      }
      return send_event(port_id, event);
    });
  Status        result = Status::Ok();
  if (is_source_) {
    try {
      result = node_->Produce(*context_, outputs);
    }
    catch (const std::exception& exception) {
      result = CallbackException("produce", exception);
    }
    catch (...) {
      result = UnknownCallbackException("produce");
    }
    if (result.IsOk() && terminal_event_ports.empty() && send_event) {
      Event end_of_stream;
      end_of_stream.type = EventType::kEos;
      result = outputs.SendEvent(kInvalidPortId, end_of_stream);
    }
    if (!result.IsOk()) PublishRunError(result);
    PublishState(result.IsOk() ? "completed" : "runner_stopped", result);
    if (completion) completion(node_spec_.node_id, result);
    return result;
  }
  for (;;) {
    if (local_cancellation_.IsCancelled() ||
        operation_cancellation.IsCancelled() ||
        (workflow_cancellation_ && workflow_cancellation_->IsCancelled())) {
      result = Status::Error(StatusCode::kCancelled, "node runner cancelled");
      break;
    }
    {
      std::unique_lock<std::mutex> lock(pause_mutex_);
      pause_changed_.wait(lock, [this, &operation_cancellation] {
        return !paused_ || local_cancellation_.IsCancelled() ||
               operation_cancellation.IsCancelled();
      });
    }
    auto input = input_.Read(
      std::chrono::steady_clock::now() + std::chrono::milliseconds(100),
      local_cancellation_);
    if (!input.ok()) {
      if (input.status().Code() == StatusCode::kDeadlineExceeded) continue;
      if (input.status().Code() == StatusCode::kClosed) break;
      result = input.status();
      break;
    }
    {
      std::unique_lock<std::mutex> lock(pause_mutex_);
      pause_changed_.wait(lock, [this, &operation_cancellation] {
        return !paused_ || local_cancellation_.IsCancelled() ||
               operation_cancellation.IsCancelled();
      });
    }
    if (local_cancellation_.IsCancelled() ||
        operation_cancellation.IsCancelled()) {
      result = Status::Error(StatusCode::kCancelled, "node runner cancelled");
      break;
    }
    const auto& item           = input.value();
    const auto* input_event    = std::get_if<Event>(&item.payload);
    const bool  all_inputs_eos = input_event &&
                                 input_event->type == EventType::kEos &&
                                 AllInputsReachedEos(item);
    for (;;) {
      std::unique_lock<std::mutex> lifecycle_lock(lifecycle_mutex_);
      bool                         pause_observed = false;
      {
        std::lock_guard<std::mutex> pause_lock(pause_mutex_);
        pause_observed = paused_;
      }
      if (pause_observed) {
        lifecycle_lock.unlock();
        std::unique_lock<std::mutex> wait_lock(pause_mutex_);
        pause_changed_.wait(wait_lock, [this, &operation_cancellation] {
          return !paused_ || local_cancellation_.IsCancelled() ||
                 operation_cancellation.IsCancelled();
        });
        if (local_cancellation_.IsCancelled() ||
            operation_cancellation.IsCancelled()) {
          result = Status::Error(StatusCode::kCancelled,
                                 "node runner cancelled");
          break;
        }
        continue;
      }
      try {
        if (const auto* buffer = std::get_if<BufferPtr>(&item.payload)) {
          result = node_->HandleData(item.input_port_id,
                                     *buffer,
                                     *context_,
                                     outputs);
        }
        else {
          result = node_->HandleEvent(item.input_port_id,
                                      std::get<Event>(item.payload),
                                      *context_,
                                      outputs);
        }
      }
      catch (const std::exception& exception) {
        result = CallbackException("handler", exception);
      }
      catch (...) {
        result = UnknownCallbackException("handler");
      }
      break;
    }
    if (!result.IsOk()) {
      PublishRunError(result);
      break;
    }
    if (all_inputs_eos) {
      // Framework-owned EOS propagation: once every connected input has seen
      // EOS and the node has not sent a terminal event through its emitter,
      // broadcast EOS to all output ports. Port 0 (kInvalidPortId) means
      // "every output port of this node" on the EmitEvent side.
      if (terminal_event_ports.empty() && send_event) {
        Event end_of_stream;
        end_of_stream.type = EventType::kEos;
        result             = outputs.SendEvent(kInvalidPortId, end_of_stream);
      }
      if (!result.IsOk()) PublishRunError(result);
      break;
    }
  }
  PublishState(result.IsOk() ? "completed" : "runner_stopped", result);
  if (completion) completion(node_spec_.node_id, result);
  return result;
}

PushResult NodeRunner::Push(QueueItem item, Deadline deadline)
{
  return input_.Push(std::move(item), deadline, local_cancellation_);
}

Status NodeRunner::Pause(PauseMode mode)
{
  // Match Resume/Stop's lock order. Run never holds pause_mutex_ while it
  // enters a lifecycle callback, so taking lifecycle_mutex_ first is safe.
  std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
  if (!started_ || stopped_) return Status::Ok();
  {
    std::lock_guard<std::mutex> lock(pause_mutex_);
    if (paused_) return Status::Ok();
    paused_ = true;
  }
  Status status;
  try {
    status = node_->Pause(mode, *context_);
  }
  catch (const std::exception& exception) {
    status = CallbackException("pause", exception);
  }
  catch (...) {
    status = UnknownCallbackException("pause");
  }
  if (!status.IsOk()) {
    std::lock_guard<std::mutex> pause_lock(pause_mutex_);
    paused_ = false;
    pause_changed_.notify_all();
    return status;
  }
  PublishState("paused", status);
  return status;
}

Status NodeRunner::Resume()
{
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  if (!started_ || stopped_) return Status::Ok();
  Status status;
  try {
    status = node_->Resume(*context_);
  }
  catch (const std::exception& exception) {
    status = CallbackException("resume", exception);
  }
  catch (...) {
    status = UnknownCallbackException("resume");
  }
  if (!status.IsOk()) return status;
  {
    std::lock_guard<std::mutex> pause_lock(pause_mutex_);
    paused_ = false;
  }
  pause_changed_.notify_all();
  PublishState("running", status);
  return status;
}

Status NodeRunner::RequestStop()
{
  local_cancellation_.Cancel();
  pause_changed_.notify_all();
  return Status::Ok();
}

void NodeRunner::SetDispatchPaused(bool paused)
{
  { std::lock_guard<std::mutex> lock(pause_mutex_); paused_ = paused; }
  pause_changed_.notify_all();
}

Status NodeRunner::Stop(StopReason reason)
{
  if (g_running_runners.count(this) != 0) {
    RequestStop();
    return Status::Ok();
  }
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  if (stopped_ || !started_) return Status::Ok();
  Status status;
  try {
    status = node_->Stop(reason, *context_);
  }
  catch (const std::exception& exception) {
    status = CallbackException("stop", exception);
  }
  catch (...) {
    status = UnknownCallbackException("stop");
  }
  stopped_          = true;
  PublishState("stopped", status);
  return status;
}

}   // namespace graph
