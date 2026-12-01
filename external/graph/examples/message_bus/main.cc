#include "graph/transport/message_bus.h"
#include <atomic>
#include <chrono>
#include <iostream>

int main() {
  using namespace graph;
  using namespace std::chrono_literals;
  MessageBus bus;
  std::atomic<int> count{0};
  auto subscription = bus.Subscribe(
      "demo/state", SubscriptionOptions{}, [&](const Message& message) {
        ++count;
        std::cout << "message topic: " << message.topic << '\n';
      });
  if (!subscription.ok()) return 1;
  Message message;
  message.type = MessageType::kStateChanged;
  message.topic = "demo/state";
  message.graph_id = "message-bus-example";
  message.attributes.emplace("state", "running");
  if (!bus.Publish(message).IsOk()) return 1;
  if (!bus.Drain(std::chrono::steady_clock::now() + 1s).IsOk()) return 1;
  if (count != 1) return 1;
  std::cout << "message bus delivered: " << count.load() << '\n';
  bus.Shutdown();
  return 0;
}
