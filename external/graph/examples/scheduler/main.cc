#include "graph/runtime/scheduler.h"
#include <chrono>
#include <iostream>
#include <thread>

int main() {
  using namespace graph;
  using namespace std::chrono_literals;
  Scheduler scheduler(2);
  auto operation = scheduler.Submit(
      "examples/scheduler/task", 1, [](const CancellationToken& token) {
        while (!token.IsCancelled()) std::this_thread::sleep_for(1ms);
        return Status::Error(StatusCode::kCancelled, "task cancelled by demo");
      });
  std::this_thread::sleep_for(10ms);
  if (!operation.Cancel().IsOk()) return 1;
  const auto status = operation.Wait(std::chrono::steady_clock::now() + 1s);
  if (status.Code() != StatusCode::kCancelled) return 1;
  std::cout << "scheduler task cancelled\n";
  scheduler.Shutdown();
  return 0;
}
