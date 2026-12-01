#ifndef GRAPH_RUNTIME_QUEUE_H_
#define GRAPH_RUNTIME_QUEUE_H_
#include "graph/common/deadline.h"
#include "graph/common/status_or.h"
#include "graph/model/buffer.h"
#include "graph/model/edge.h"
#include "graph/model/event.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>
#include <variant>

namespace graph {
struct QueueItem
{
  PortId                         input_port_id = kInvalidPortId;
  EdgeId                         edge_id       = kInvalidEdgeId;
  ProducerId                     producer_id   = kInvalidProducerId;
  std::variant<BufferPtr, Event> payload;
};

inline Status ValidateQueueItem(const QueueItem& item)
{
  if (const auto* buffer = std::get_if<BufferPtr>(&item.payload)) {
    if (!*buffer)
      return Status::Error(StatusCode::kInvalidArgument,
                           "queue item has a null buffer");
    return Status::Ok();
  }
  return ValidateEvent(std::get<Event>(item.payload));
}

class CancellationToken
{
public:
  CancellationToken();
  void Cancel() noexcept;
  bool IsCancelled() const noexcept;

private:
  friend class Queue;

  struct State
  {
    struct CallbackSlot
    {
      std::mutex            mutex;
      bool                  active = true;
      std::function<void()> callback;
    };

    std::atomic<bool> cancelled{false};
    std::mutex        mutex;
    std::uint64_t     next_callback_id = 1;
    std::unordered_map<std::uint64_t, std::shared_ptr<CallbackSlot>> callbacks;
  };

  std::uint64_t          RegisterCallback(std::function<void()> callback) const;
  void                   UnregisterCallback(std::uint64_t callback_id) const;
  std::shared_ptr<State> state_;
};
enum class PushDisposition : std::uint8_t
{
  kAccepted,
  kDropped,
  kClosed
};

struct PushResult
{
  PushDisposition disposition = PushDisposition::kClosed;
  Status          status = Status::Error(StatusCode::kClosed, "queue closed");
};

class Queue
{
public:
  explicit Queue(std::size_t  capacity = 1024,
                 Backpressure policy   = Backpressure::kBlock);
  PushResult          Push(QueueItem                item,
                           Deadline                 deadline,
                           const CancellationToken& token);
  Status              Close(Status status = Status::Ok());
  StatusOr<QueueItem> Read(Deadline deadline, const CancellationToken& token);
  std::size_t         DroppedCount() const noexcept;

private:
  enum class Terminal
  {
    kOpen,
    kClosed
  };
  std::size_t             capacity_;
  Backpressure            policy_;
  mutable std::mutex      mutex_;
  std::condition_variable cv_read_, cv_write_;
  std::deque<QueueItem>   queue_;
  Terminal                terminal_        = Terminal::kOpen;
  Status                  terminal_status_ = Status::Ok();
  std::size_t             dropped_         = 0;
};
}   // namespace graph
#endif
