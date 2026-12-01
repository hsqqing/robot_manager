#ifndef GRAPH_RUNTIME_SCHEDULER_H_
#define GRAPH_RUNTIME_SCHEDULER_H_

#include "graph/common/deadline.h"
#include "graph/common/status.h"
#include "graph/runtime/queue.h"
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace graph {
namespace internal {
struct OperationState
{
  std::promise<Status>       promise;
  std::shared_future<Status> future = promise.get_future().share();
  CancellationToken          cancellation;
};
}   // namespace internal

class OperationHandle
{
public:
  OperationHandle() = default;

  OperationHandle(std::string                               command_id,
                  std::uint64_t                             accepted_revision,
                  std::shared_ptr<internal::OperationState> state)
    : command_id_(std::move(command_id))
    , accepted_revision_(accepted_revision)
    , state_(std::move(state))
  {}

  const std::string& command_id() const noexcept { return command_id_; }

  std::uint64_t accepted_revision() const noexcept
  {
    return accepted_revision_;
  }

  bool valid() const noexcept { return static_cast<bool>(state_); }

  Status Wait(Deadline deadline) const;
  Status Cancel();

private:
  std::string                               command_id_;
  std::uint64_t                             accepted_revision_ = 0;
  std::shared_ptr<internal::OperationState> state_;
};

class Scheduler
{
public:
  using Task = std::function<Status(const CancellationToken&)>;
  explicit Scheduler(std::size_t worker_count = 0);
  ~Scheduler();
  Scheduler(const Scheduler&)                 = delete;
  Scheduler&      operator=(const Scheduler&) = delete;
  OperationHandle Submit(std::string   command_id,
                         std::uint64_t revision,
                         Task          task);
  OperationHandle Submit(std::string             command_id,
                         std::uint64_t           revision,
                         std::function<Status()> task);
  void            Shutdown();

  std::size_t worker_count() const noexcept { return workers_.size(); }

private:
  struct WorkItem
  {
    std::string                               command_id;
    Task                                      task;
    std::shared_ptr<internal::OperationState> state;
  };

  void                    WorkerLoop();
  mutable std::mutex      mutex_;
  std::condition_variable work_available_;
  std::deque<WorkItem>    queue_;
  std::unordered_map<std::string, std::weak_ptr<internal::OperationState>>
                           operations_;
  std::vector<std::thread> workers_;
  bool                     stopped_ = false;
};
}   // namespace graph
#endif
