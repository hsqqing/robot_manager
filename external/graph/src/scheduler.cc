#include "graph/runtime/scheduler.h"
#include <algorithm>
#include <exception>

namespace graph {
Status OperationHandle::Wait(Deadline deadline) const
{
  if (!state_)
    return Status::Error(StatusCode::kFailedPrecondition,
                         "operation handle is empty");
  if (state_->future.wait_until(deadline) == std::future_status::timeout)
    return Status::Error(StatusCode::kDeadlineExceeded,
                         "operation wait deadline",
                         FailureClass::kRetryable);
  return state_->future.get();
}

Status OperationHandle::Cancel()
{
  if (!state_)
    return Status::Error(StatusCode::kFailedPrecondition,
                         "operation handle is empty");
  state_->cancellation.Cancel();
  return Status::Ok();
}

Scheduler::Scheduler(std::size_t worker_count)
{
  if (worker_count == 0) {
    const auto detected = std::thread::hardware_concurrency();
    worker_count = std::max<std::size_t>(1, detected == 0 ? 1 : detected);
  }
  workers_.reserve(worker_count);
  try {
    for (std::size_t index = 0; index < worker_count; ++index)
      workers_.emplace_back([this] { WorkerLoop(); });
  }
  catch (...) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stopped_ = true;
    }
    work_available_.notify_all();
    for (auto& worker : workers_)
      if (worker.joinable()) worker.join();
    throw;
  }
}

Scheduler::~Scheduler()
{
  Shutdown();
}

OperationHandle Scheduler::Submit(std::string   command_id,
                                  std::uint64_t revision,
                                  Task          task)
{
  auto            state = std::make_shared<internal::OperationState>();
  OperationHandle handle(command_id, revision, state);
  if (command_id.empty() || !task) {
    state->promise.set_value(Status::Error(StatusCode::kInvalidArgument,
                                           "command id and task are required"));
    return handle;
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopped_) {
      state->promise.set_value(
        Status::Error(StatusCode::kUnavailable, "scheduler stopped"));
      return handle;
    }
    const auto existing = operations_.find(command_id);
    if (existing != operations_.end() && !existing->second.expired()) {
      state->promise.set_value(Status::Error(StatusCode::kAlreadyExists,
                                             "command id is already active"));
      return handle;
    }
    operations_[command_id] = state;
    queue_.push_back({command_id, std::move(task), state});
  }
  work_available_.notify_one();
  return handle;
}

OperationHandle Scheduler::Submit(std::string             command_id,
                                  std::uint64_t           revision,
                                  std::function<Status()> task)
{
  if (!task)
    return Submit(std::move(command_id), revision, Task{});
  return Submit(std::move(command_id),
                revision,
                [task = std::move(task)](const CancellationToken& token) {
                  if (token.IsCancelled())
                    return Status::Error(StatusCode::kCancelled,
                                         "operation cancelled");
                  return task();
                });
}

void Scheduler::WorkerLoop()
{
  for (;;) {
    WorkItem item;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      work_available_.wait(lock,
                           [this] { return stopped_ || !queue_.empty(); });
      if (queue_.empty()) {
        if (stopped_) return;
        continue;
      }
      item = std::move(queue_.front());
      queue_.pop_front();
    }
    Status result;
    if (item.state->cancellation.IsCancelled()) {
      result = Status::Error(StatusCode::kCancelled, "operation cancelled");
    }
    else {
      try {
        result = item.task(item.state->cancellation);
      }
      catch (const std::exception& exception) {
        result = Status::Error(
          StatusCode::kInternal,
          std::string("scheduler task threw: ") + exception.what());
      }
      catch (...) {
        result = Status::Error(StatusCode::kInternal,
                               "scheduler task threw an unknown exception");
      }
    }
    // Retire the command id before publishing the result: once Wait()
    // observes the future, a Submit with the same command id must already be
    // acceptable instead of failing with kAlreadyExists.
    {
      std::lock_guard<std::mutex> lock(mutex_);
      const auto                  iterator =
        operations_.find(item.command_id);
      if (iterator != operations_.end() && iterator->second.lock() == item.state)
        operations_.erase(iterator);
    }
    item.state->promise.set_value(std::move(result));
  }
}

void Scheduler::Shutdown()
{
  std::deque<WorkItem> pending;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!stopped_) {
      stopped_ = true;
      pending.swap(queue_);
      for (auto& operation : operations_)
        if (auto state = operation.second.lock())
          state->cancellation.Cancel();
    }
  }
  for (auto& item : pending) {
    item.state->cancellation.Cancel();
    item.state->promise.set_value(
      Status::Error(StatusCode::kCancelled, "scheduler shutdown"));
  }
  work_available_.notify_all();
  // A task may reach Shutdown through a node callback (WorkflowInstance::Stop
  // from inside HandleData). Joining the calling worker would deadlock, so
  // leave that worker running; it observes stopped_ after its task returns and
  // exits, and a later Shutdown (always issued by the destructor) joins it.
  std::vector<std::thread> joinable;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto                  self = std::this_thread::get_id();
    for (auto& worker : workers_)
      if (worker.joinable() && worker.get_id() != self)
        joinable.push_back(std::move(worker));
  }
  for (auto& worker : joinable) worker.join();
  {
    std::lock_guard<std::mutex> lock(mutex_);
    workers_.erase(std::remove_if(workers_.begin(),
                                  workers_.end(),
                                  [](const std::thread& worker) {
                                    return !worker.joinable();
                                  }),
                   workers_.end());
    operations_.clear();
  }
}
}   // namespace graph
