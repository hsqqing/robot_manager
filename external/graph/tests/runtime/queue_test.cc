#include "graph/runtime/queue.h"
#include "tests/support/test.h"
#include <atomic>
#include <chrono>
#include <thread>

namespace {
void QueueBasics()
{
  using namespace graph;
  using namespace std::chrono_literals;
  CancellationToken token;
  Queue             queue(1, Backpressure::kDropNewest);
  Buffer            first_buffer;
  first_buffer.type_id = "text/plain";
  first_buffer.payload = std::string("first");
  QueueItem first;
  first.input_port_id = 1;
  first.payload       = MakeBuffer(std::move(first_buffer));
  GRAPH_EXPECT_EQ(
    queue.Push(std::move(first), std::chrono::steady_clock::now() + 1s, token)
      .disposition,
    PushDisposition::kAccepted);
  Buffer second_buffer;
  second_buffer.type_id = "text/plain";
  second_buffer.payload = std::string("second");
  QueueItem second;
  second.input_port_id = 1;
  second.payload       = MakeBuffer(std::move(second_buffer));
  GRAPH_EXPECT_EQ(
    queue.Push(std::move(second), std::chrono::steady_clock::now() + 1s, token)
      .disposition,
    PushDisposition::kDropped);
  GRAPH_EXPECT_EQ(queue.DroppedCount(), std::size_t{1});
  QueueItem eos;
  eos.input_port_id = 1;
  eos.payload       = Event{EventType::kEos};
  GRAPH_EXPECT_EQ(
    queue.Push(std::move(eos), std::chrono::steady_clock::now() + 1s, token)
      .disposition,
    PushDisposition::kAccepted);
  auto item = queue.Read(std::chrono::steady_clock::now() + 1s, token);
  GRAPH_EXPECT_TRUE(item.ok());
  GRAPH_EXPECT_TRUE(std::holds_alternative<Event>(item->payload));
  GRAPH_EXPECT_STATUS_OK(queue.Close());
  auto closed = queue.Read(std::chrono::steady_clock::now() + 1s, token);
  GRAPH_EXPECT_CODE(closed.status(), StatusCode::kClosed);
  QueueItem after_close;
  after_close.payload = MakeBuffer(Buffer{});
  GRAPH_EXPECT_CODE(queue.Push(std::move(after_close),
                              std::chrono::steady_clock::now() + 1s,
                              token)
                     .status,
                    StatusCode::kClosed);

  CancellationToken blocked_token;
  Queue             blocked(1, Backpressure::kBlock);
  QueueItem         value;
  value.payload = MakeBuffer(Buffer{});
  GRAPH_EXPECT_EQ(
    blocked
      .Push(
        std::move(value), std::chrono::steady_clock::now() + 1s, blocked_token)
      .disposition,
    PushDisposition::kAccepted);
  blocked_token.Cancel();
  QueueItem next;
  next.payload              = MakeBuffer(Buffer{});
  const auto cancelled_push = blocked.Push(
    std::move(next), std::chrono::steady_clock::now() + 1s, blocked_token);
  GRAPH_EXPECT_CODE(cancelled_push.status, StatusCode::kCancelled);

  Queue free_queue(2, Backpressure::kBlock);
  QueueItem cancelled_item;
  cancelled_item.payload = MakeBuffer(Buffer{});
  GRAPH_EXPECT_EQ(
    free_queue
      .Push(std::move(cancelled_item),
            std::chrono::steady_clock::now() + 1s,
            blocked_token)
      .disposition,
    PushDisposition::kClosed);
}

// A cancellation must wake a pusher blocked on a full queue immediately
// instead of leaving it asleep until its deadline: the token callback
// notifies while holding the queue lock, so the wakeup cannot be lost in
// the window between the waiter's last check and its park.
void CancellationWakesBlockedPusher()
{
  using namespace graph;
  using namespace std::chrono_literals;
  CancellationToken token;
  Queue             queue(1, Backpressure::kBlock);
  QueueItem         first;
  first.payload = MakeBuffer(Buffer{});
  GRAPH_EXPECT_EQ(
    queue.Push(std::move(first), std::chrono::steady_clock::now() + 1s, token)
      .disposition,
    PushDisposition::kAccepted);

  std::atomic<bool> returned_cancelled{false};
  std::thread       waiter([&] {
    QueueItem second;
    second.payload = MakeBuffer(Buffer{});
    const auto result =
      queue.Push(std::move(second), std::chrono::steady_clock::now() + 60s, token);
    returned_cancelled.store(result.status.Code() == StatusCode::kCancelled);
  });
  std::this_thread::sleep_for(50ms);
  const auto cancelled_at = std::chrono::steady_clock::now();
  token.Cancel();
  waiter.join();
  GRAPH_EXPECT_TRUE(returned_cancelled.load());
  // Far below the 60s deadline; generous margin keeps TSAN runs stable.
  GRAPH_EXPECT_TRUE(std::chrono::steady_clock::now() - cancelled_at < 5s);
}

void QueueContracts()
{
  QueueBasics();
  CancellationWakesBlockedPusher();
}
}   // namespace

int main()
{
  return graph::test::Run("runtime/queue", &QueueContracts);
}
