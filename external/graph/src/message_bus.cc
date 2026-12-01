#include "graph/transport/message_bus.h"
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

namespace graph::internal {
struct MessageBusState
{
  struct Entry
  {
    std::string         topic;
    SubscriptionOptions options;
    MessageHandler      handler;
    std::deque<Message> queue;
  };

  std::mutex                     mutex;
  std::condition_variable        available;
  std::condition_variable        drained;
  std::map<std::uint64_t, Entry> entries;
  std::uint64_t                  next_id         = 1;
  std::size_t                    active_handlers = 0;
  std::size_t                    failed_handlers = 0;
  bool                           stopped         = false;
  std::thread                    dispatcher;
};
}   // namespace graph::internal

namespace graph {
namespace {
bool HasPending(const internal::MessageBusState& state)
{
  for (const auto& entry : state.entries)
    if (!entry.second.queue.empty()) return true;
  return false;
}

void DispatchLoop(const std::shared_ptr<internal::MessageBusState>& state)
{
  for (;;) {
    Message        message;
    MessageHandler handler;
    {
      std::unique_lock<std::mutex> lock(state->mutex);
      state->available.wait(
        lock, [&] { return state->stopped || HasPending(*state); });
      if (!HasPending(*state)) {
        if (state->stopped) return;
        continue;
      }
      auto selected = state->entries.end();
      for (auto iterator = state->entries.begin();
           iterator != state->entries.end();
           ++iterator) {
        if (iterator->second.queue.empty()) continue;
        if (selected == state->entries.end() ||
            iterator->second.options.priority >
              selected->second.options.priority)
          selected = iterator;
      }
      message = std::move(selected->second.queue.front());
      selected->second.queue.pop_front();
      handler = selected->second.handler;
      ++state->active_handlers;
    }
    try {
      handler(message);
    }
    catch (...) {
      std::lock_guard<std::mutex> lock(state->mutex);
      ++state->failed_handlers;
    }
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      --state->active_handlers;
      if (!HasPending(*state) && state->active_handlers == 0)
        state->drained.notify_all();
    }
  }
}
}   // namespace

Subscription::Subscription(std::weak_ptr<internal::MessageBusState> state,
                           std::uint64_t subscription_id,
                           std::string   topic)
  : state_(std::move(state))
  , subscription_id_(subscription_id)
  , topic_(std::move(topic))
{}

Subscription::~Subscription()
{
  Reset();
}

Subscription::Subscription(Subscription&& other) noexcept
  : state_(std::move(other.state_))
  , subscription_id_(other.subscription_id_)
  , topic_(std::move(other.topic_))
{
  other.subscription_id_ = 0;
}

Subscription& Subscription::operator=(Subscription&& other) noexcept
{
  if (this == &other) return *this;
  Reset();
  state_                 = std::move(other.state_);
  subscription_id_       = other.subscription_id_;
  topic_                 = std::move(other.topic_);
  other.subscription_id_ = 0;
  return *this;
}

void Subscription::Reset() noexcept
{
  if (subscription_id_ == 0) return;
  if (auto state = state_.lock()) {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->entries.erase(subscription_id_);
    if (!HasPending(*state) && state->active_handlers == 0)
      state->drained.notify_all();
  }
  subscription_id_ = 0;
  topic_.clear();
}

MessageBus::MessageBus()
  : state_(std::make_shared<internal::MessageBusState>())
{
  state_->dispatcher = std::thread([state = state_] { DispatchLoop(state); });
}

MessageBus::~MessageBus()
{
  Shutdown();
}

StatusOr<Subscription> MessageBus::Subscribe(const std::string&         topic,
                                             const SubscriptionOptions& options,
                                             MessageHandler             handler)
{
  if (topic.empty() || !handler)
    return Status::Error(StatusCode::kInvalidArgument,
                         "topic and handler are required");
  if (options.capacity == 0)
    return Status::Error(StatusCode::kInvalidArgument,
                         "subscription capacity must be positive");
  if (options.durable || options.require_ack)
    return Status::Error(StatusCode::kFailedPrecondition,
                         "durable and acknowledged subscriptions are not "
                         "supported by the in-process bus");
  std::lock_guard<std::mutex> lock(state_->mutex);
  if (state_->stopped)
    return Status::Error(StatusCode::kUnavailable, "message bus stopped");
  const auto id = state_->next_id++;
  state_->entries.emplace(
    id,
    internal::MessageBusState::Entry{topic, options, std::move(handler), {}});
  return Subscription(state_, id, topic);
}

Status MessageBus::Publish(const Message& message)
{
  if (message.topic.empty())
    return Status::Error(StatusCode::kInvalidArgument, "topic is required");
  bool matched = false;
  bool full    = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->stopped)
      return Status::Error(StatusCode::kUnavailable, "message bus stopped");
    for (auto& entry : state_->entries) {
      if (entry.second.topic != message.topic) continue;
      matched = true;
      if (entry.second.queue.size() >= entry.second.options.capacity) {
        full = true;
        continue;
      }
      entry.second.queue.push_back(message);
    }
  }
  if (matched) state_->available.notify_one();
  return full ? Status::Error(StatusCode::kResourceExhausted,
                              "one or more subscription queues are full",
                              FailureClass::kRetryable)
              : Status::Ok();
}

Status MessageBus::Drain(Deadline deadline)
{
  std::unique_lock<std::mutex> lock(state_->mutex);
  if (!state_->drained.wait_until(lock, deadline, [&] {
        return !HasPending(*state_) && state_->active_handlers == 0;
      }))
    return Status::Error(StatusCode::kDeadlineExceeded,
                         "message bus drain deadline",
                         FailureClass::kRetryable);
  return Status::Ok();
}

void MessageBus::Shutdown()
{
  if (!state_) return;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->stopped && !state_->dispatcher.joinable()) return;
    state_->stopped = true;
  }
  state_->available.notify_all();
  if (state_->dispatcher.joinable()) state_->dispatcher.join();
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->entries.clear();
}

std::size_t MessageBus::FailedHandlerCount() const noexcept
{
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->failed_handlers;
}
}   // namespace graph
