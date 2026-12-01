#include "graph/runtime/queue.h"
#include <any>
#include <chrono>
#include <iostream>
#include <string>

int main() {
  using namespace graph;
  using namespace std::chrono_literals;
  CancellationToken cancellation;
  Queue queue(2, Backpressure::kDropOldest);

  auto make_buffer = [](const char* text) {
    Buffer buffer;
    buffer.type_id = "text/plain";
    buffer.payload = std::string(text);
    return MakeBuffer(std::move(buffer));
  };
  QueueItem first;
  first.input_port_id = 1;
  first.payload = make_buffer("first");
  QueueItem second;
  second.input_port_id = 1;
  second.payload = make_buffer("second");
  if (queue.Push(std::move(first), std::chrono::steady_clock::now() + 1s,
                 cancellation).disposition != PushDisposition::kAccepted)
    return 1;
  if (queue.Push(std::move(second), std::chrono::steady_clock::now() + 1s,
                 cancellation).disposition != PushDisposition::kAccepted)
    return 1;

  QueueItem eos;
  eos.input_port_id = 1;
  eos.payload = Event{EventType::kEos};
  if (queue.Push(std::move(eos), std::chrono::steady_clock::now() + 1s,
                 cancellation).disposition != PushDisposition::kAccepted)
    return 1;
  if (queue.DroppedCount() != 1) return 1;

  auto item = queue.Read(std::chrono::steady_clock::now() + 1s, cancellation);
  if (!item.ok()) return 1;
  const auto& buffer = std::get<BufferPtr>(item->payload);
  std::cout << "buffer: " << *std::any_cast<std::string>(&buffer->payload)
            << '\n';
  item = queue.Read(std::chrono::steady_clock::now() + 1s, cancellation);
  if (!item.ok() || !std::holds_alternative<Event>(item->payload)) return 1;
  std::cout << "event: EOS\n";
  return 0;
}
