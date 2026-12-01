#include "graph/runtime/queue.h"
#include <algorithm>

namespace graph {
namespace {
Status ClosedStatus(const Status& status)
{
  return status.IsOk()
           ? Status::Error(StatusCode::kClosed, "queue closed")
           : status;
}
}   // namespace

Queue::Queue(std::size_t capacity, Backpressure policy)
  : capacity_(capacity)
  , policy_(policy)
{}

PushResult Queue::Push(QueueItem                item,
                       Deadline                 deadline,
                       const CancellationToken& token)
{
  if (capacity_ == 0)
    return {PushDisposition::kClosed,
            Status::Error(StatusCode::kInvalidArgument,
                          "queue capacity must be positive")};
  auto valid = ValidateQueueItem(item);
  if (!valid.IsOk()) return {PushDisposition::kClosed, valid};
  if (token.IsCancelled())
    return {
      PushDisposition::kClosed,
      Status::Error(
        StatusCode::kCancelled, "push cancelled", FailureClass::kRetryable)};
  const auto callback_id = token.RegisterCallback([this] {
    // Hold the queue lock while notifying: a waiter releases the lock only
    // when it parks on the condition variable, so a cancellation firing in
    // the window between the waiter's last IsCancelled() check and its park
    // is still ordered before the park and cannot be missed. Without this,
    // a blocked Push/Read would only wake at its full deadline.
    std::lock_guard<std::mutex> lock(mutex_);
    cv_read_.notify_all();
    cv_write_.notify_all();
  });

  struct CallbackGuard
  {
    const CancellationToken& token;
    std::uint64_t            callback_id;

    ~CallbackGuard() { token.UnregisterCallback(callback_id); }
  } callback_guard{token, callback_id};

  std::unique_lock<std::mutex> lock(mutex_);
  if (terminal_ != Terminal::kOpen)
    return {PushDisposition::kClosed,
            terminal_status_.IsOk()
              ? Status::Error(StatusCode::kClosed, "queue closed")
              : terminal_status_};
  if (token.IsCancelled())
    return {
      PushDisposition::kClosed,
      Status::Error(
        StatusCode::kCancelled, "push cancelled", FailureClass::kRetryable)};
  const bool incoming_event = std::holds_alternative<Event>(item.payload);
  if (!incoming_event && policy_ == Backpressure::kLatest) {
    const auto old_size = queue_.size();
    queue_.erase(std::remove_if(queue_.begin(),
                                queue_.end(),
                                [](const QueueItem& queued_item) {
                                  return std::holds_alternative<BufferPtr>(
                                    queued_item.payload);
                                }),
                 queue_.end());
    dropped_ += old_size - queue_.size();
  }
  while (queue_.size() >= capacity_) {
    const auto oldest_buffer  = std::find_if(
      queue_.begin(), queue_.end(), [](const QueueItem& queued_item) {
        return std::holds_alternative<BufferPtr>(queued_item.payload);
      });
    if (incoming_event && oldest_buffer != queue_.end() &&
        policy_ != Backpressure::kBlock) {
      queue_.erase(oldest_buffer);
      ++dropped_;
      break;
    }
    if (!incoming_event && policy_ == Backpressure::kDropNewest) {
      ++dropped_;
      return {PushDisposition::kDropped, Status::Ok()};
    }
    if (!incoming_event && policy_ == Backpressure::kDropOldest) {
      if (oldest_buffer == queue_.end()) {
        ++dropped_;
        return {PushDisposition::kDropped, Status::Ok()};
      }
      queue_.erase(oldest_buffer);
      ++dropped_;
      break;
    }
    if (!incoming_event && policy_ == Backpressure::kFail)
      return {PushDisposition::kClosed,
              Status::Error(StatusCode::kResourceExhausted, "queue full")};
    if (token.IsCancelled())
      return {
        PushDisposition::kClosed,
        Status::Error(
          StatusCode::kCancelled, "push cancelled", FailureClass::kRetryable)};
    if (cv_write_.wait_until(lock, deadline) == std::cv_status::timeout &&
        queue_.size() >= capacity_)
      return {PushDisposition::kClosed,
              Status::Error(StatusCode::kDeadlineExceeded,
                            "push deadline",
                            FailureClass::kRetryable)};
    if (terminal_ != Terminal::kOpen)
      return {PushDisposition::kClosed, ClosedStatus(terminal_status_)};
  }
  queue_.push_back(std::move(item));
  cv_read_.notify_one();
  return {PushDisposition::kAccepted, Status::Ok()};
}

Status Queue::Close(Status status)
{
  std::lock_guard<std::mutex> lock(mutex_);
  if (terminal_ != Terminal::kOpen) return terminal_status_;
  terminal_        = Terminal::kClosed;
  terminal_status_ = status;
  cv_read_.notify_all();
  cv_write_.notify_all();
  return Status::Ok();
}

StatusOr<QueueItem> Queue::Read(Deadline                 deadline,
                                const CancellationToken& token)
{
  if (capacity_ == 0)
    return Status::Error(StatusCode::kInvalidArgument,
                         "queue capacity must be positive");
  const auto callback_id = token.RegisterCallback([this] {
    // Same ordering guarantee as in Push: notify while holding the queue
    // lock so a cancellation cannot be missed by a waiter about to park.
    std::lock_guard<std::mutex> lock(mutex_);
    cv_read_.notify_all();
    cv_write_.notify_all();
  });

  struct CallbackGuard
  {
    const CancellationToken& token;
    std::uint64_t            callback_id;

    ~CallbackGuard() { token.UnregisterCallback(callback_id); }
  } callback_guard{token, callback_id};

  std::unique_lock<std::mutex> lock(mutex_);
  for (;;) {
    if (token.IsCancelled())
      return Status::Error(
        StatusCode::kCancelled, "read cancelled", FailureClass::kRetryable);
    if (!queue_.empty()) {
      auto item = std::move(queue_.front());
      queue_.pop_front();
      cv_write_.notify_one();
      return item;
    }
    if (terminal_ != Terminal::kOpen)
      return ClosedStatus(terminal_status_);
    if (cv_read_.wait_until(lock, deadline) == std::cv_status::timeout)
      return Status::Error(StatusCode::kDeadlineExceeded,
                           "read deadline",
                           FailureClass::kRetryable);
  }
}

std::size_t Queue::DroppedCount() const noexcept
{
  std::lock_guard<std::mutex> lock(mutex_);
  return dropped_;
}

}   // namespace graph
