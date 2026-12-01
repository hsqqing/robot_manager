#include "graph/transport/message_bus.h"
#include "tests/support/test.h"
#include <atomic>
#include <chrono>

namespace {
void MessageBusContracts()
{
  using namespace graph;
  using namespace std::chrono_literals;
  MessageBus       bus;
  std::atomic<int> delivered{0};
  auto             subscription =
    bus.Subscribe("test/topic",
                  SubscriptionOptions{2, false, false, 4},
                  [&](const Message& message) {
                    GRAPH_EXPECT_EQ(message.graph_id, std::string("graph-1"));
                    ++delivered;
                  });
  GRAPH_EXPECT_TRUE(subscription.ok());
  GRAPH_EXPECT_TRUE(subscription->active());
  Message message;
  message.topic    = "test/topic";
  message.graph_id = "graph-1";
  message.type     = MessageType::kStateChanged;
  GRAPH_EXPECT_STATUS_OK(bus.Publish(message));
  GRAPH_EXPECT_STATUS_OK(bus.Drain(std::chrono::steady_clock::now() + 1s));
  GRAPH_EXPECT_EQ(delivered.load(), 1);
  subscription->Reset();
  GRAPH_EXPECT_FALSE(subscription->active());
  GRAPH_EXPECT_STATUS_OK(bus.Publish(message));
  GRAPH_EXPECT_STATUS_OK(bus.Drain(std::chrono::steady_clock::now() + 1s));
  GRAPH_EXPECT_EQ(delivered.load(), 1);
  auto invalid =
    bus.Subscribe("", SubscriptionOptions{}, [](const Message&) {});
  GRAPH_EXPECT_CODE(invalid.status(), StatusCode::kInvalidArgument);
  auto throwing =
    bus.Subscribe("throw", SubscriptionOptions{}, [](const Message&) {
      throw std::runtime_error("handler failed");
    });
  GRAPH_EXPECT_TRUE(throwing.ok());
  Message error_message;
  error_message.topic = "throw";
  GRAPH_EXPECT_STATUS_OK(bus.Publish(error_message));
  GRAPH_EXPECT_STATUS_OK(bus.Drain(std::chrono::steady_clock::now() + 1s));
  GRAPH_EXPECT_EQ(bus.FailedHandlerCount(), std::size_t{1});
  bus.Shutdown();
  GRAPH_EXPECT_CODE(bus.Publish(message), StatusCode::kUnavailable);
}
}   // namespace

int main()
{
  return graph::test::Run("transport/message-bus", &MessageBusContracts);
}
