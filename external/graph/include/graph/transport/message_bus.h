#ifndef GRAPH_TRANSPORT_MESSAGE_BUS_H_
#define GRAPH_TRANSPORT_MESSAGE_BUS_H_

#include "graph/common/deadline.h"
#include "graph/common/status_or.h"
#include "graph/transport/message.h"
#include <cstddef>
#include <functional>
#include <memory>
#include <string>

namespace graph {
struct SubscriptionOptions
{
  std::size_t  capacity    = 1024;
  bool         durable     = false;
  bool         require_ack = false;
  std::uint8_t priority    = 0;
};

using MessageHandler = std::function<void(const Message&)>;

namespace internal {
struct MessageBusState;
}

class Subscription
{
public:
  Subscription() = default;
  ~Subscription();
  Subscription(Subscription&& other) noexcept;
  Subscription& operator=(Subscription&& other) noexcept;
  Subscription(const Subscription&)            = delete;
  Subscription& operator=(const Subscription&) = delete;

  const std::string& topic() const noexcept { return topic_; }

  bool active() const noexcept { return subscription_id_ != 0; }

  void Reset() noexcept;

private:
  friend class MessageBus;
  Subscription(std::weak_ptr<internal::MessageBusState> state,
               std::uint64_t                            subscription_id,
               std::string                              topic);
  std::weak_ptr<internal::MessageBusState> state_;
  std::uint64_t                            subscription_id_ = 0;
  std::string                              topic_;
};

class MessageBus
{
public:
  MessageBus();
  ~MessageBus();
  MessageBus(const MessageBus&)                       = delete;
  MessageBus&            operator=(const MessageBus&) = delete;
  StatusOr<Subscription> Subscribe(const std::string&         topic,
                                   const SubscriptionOptions& options,
                                   MessageHandler             handler);
  Status                 Publish(const Message& message);
  Status                 Drain(Deadline deadline);
  void                   Shutdown();
  std::size_t            FailedHandlerCount() const noexcept;

private:
  std::shared_ptr<internal::MessageBusState> state_;
};
}   // namespace graph
#endif
