#include "graph/runtime/scheduler.h"
#include "tests/support/test.h"
#include <atomic>
#include <chrono>
#include <thread>

namespace {
void SchedulerBasics()
{
  using namespace graph;
  using namespace std::chrono_literals;
  Scheduler scheduler(2);
  GRAPH_EXPECT_EQ(scheduler.worker_count(), std::size_t{2});
  std::atomic<bool> release_success{false};
  auto success = scheduler.Submit("success", 11, [&](const CancellationToken&) {
    while (!release_success.load()) std::this_thread::sleep_for(1ms);
    return Status::Ok();
  });
  auto duplicate = scheduler.Submit("success", 12, [] { return Status::Ok(); });
  GRAPH_EXPECT_CODE(duplicate.Wait(std::chrono::steady_clock::now() + 1s),
                    StatusCode::kAlreadyExists);
  release_success = true;
  GRAPH_EXPECT_STATUS_OK(success.Wait(std::chrono::steady_clock::now() + 1s));
  GRAPH_EXPECT_EQ(success.accepted_revision(), std::uint64_t{11});

  auto cancelled =
    scheduler.Submit("cancelled", 1, [](const CancellationToken& token) {
      while (!token.IsCancelled()) std::this_thread::sleep_for(1ms);
      return Status::Error(StatusCode::kCancelled, "cancelled");
    });
  GRAPH_EXPECT_STATUS_OK(cancelled.Cancel());
  GRAPH_EXPECT_CODE(cancelled.Wait(std::chrono::steady_clock::now() + 1s),
                    StatusCode::kCancelled);

  auto throwing = scheduler.Submit("throwing", 1, [](const CancellationToken&) {
    throw std::runtime_error("boom");
    return Status::Ok();
  });
  GRAPH_EXPECT_CODE(throwing.Wait(std::chrono::steady_clock::now() + 1s),
                    StatusCode::kInternal);
  scheduler.Shutdown();
  auto unavailable =
    scheduler.Submit("after-shutdown", 1, [] { return Status::Ok(); });
  GRAPH_EXPECT_CODE(unavailable.Wait(std::chrono::steady_clock::now() + 1s),
                    StatusCode::kUnavailable);
}

// A finished command id must be reusable as soon as Wait() observes the
// result: the worker retires the operation from the active map before
// publishing the future, so a prompt resubmission must not be rejected with
// kAlreadyExists.
void CommandIdReusableAfterCompletion()
{
  using namespace graph;
  using namespace std::chrono_literals;
  Scheduler scheduler(1);
  auto      finished =
    scheduler.Submit("reusable", 1, [](const CancellationToken&) {
      return Status::Ok();
    });
  GRAPH_EXPECT_STATUS_OK(finished.Wait(std::chrono::steady_clock::now() + 1s));
  auto reused = scheduler.Submit("reusable", 2, [](const CancellationToken&) {
    return Status::Ok();
  });
  GRAPH_EXPECT_STATUS_OK(reused.Wait(std::chrono::steady_clock::now() + 1s));
  GRAPH_EXPECT_EQ(reused.accepted_revision(), std::uint64_t{2});
}

// Shutdown may be reached from inside a task (for example through
// WorkflowInstance::Stop called from a node callback). Joining the calling
// worker would deadlock, so Shutdown must skip it and leave the final join
// to the destructor.
void ShutdownFromWithinTask()
{
  using namespace graph;
  using namespace std::chrono_literals;
  Scheduler scheduler(2);
  auto      handle = scheduler.Submit("self-shutdown",
                                 1,
                                 [&scheduler](const CancellationToken&) {
                                   scheduler.Shutdown();
                                   return Status::Ok();
                                 });
  GRAPH_EXPECT_STATUS_OK(handle.Wait(std::chrono::steady_clock::now() + 5s));
  scheduler.Shutdown();
}

void SchedulerContracts()
{
  SchedulerBasics();
  CommandIdReusableAfterCompletion();
  ShutdownFromWithinTask();
}
}   // namespace

int main()
{
  return graph::test::Run("runtime/scheduler", &SchedulerContracts);
}
