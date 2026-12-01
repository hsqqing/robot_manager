#include "graph/model/buffer.h"
#include "graph/model/event.h"
#include "tests/support/test.h"
#include <any>

namespace {
void ModelContracts()
{
  graph::Buffer buffer;
  buffer.type_id        = "text/plain";
  buffer.schema_version = 3;
  buffer.stream_id      = "stream-1";
  buffer.sequence       = 7;
  buffer.metadata.emplace("language", "en");
  buffer.payload           = std::string("hello");
  const auto shared_buffer = graph::MakeBuffer(std::move(buffer));
  GRAPH_EXPECT_TRUE(shared_buffer);
  GRAPH_EXPECT_EQ(shared_buffer->type_id, std::string("text/plain"));
  GRAPH_EXPECT_EQ(*std::any_cast<std::string>(&shared_buffer->payload),
                  std::string("hello"));

  graph::Event eos;
  eos.type = graph::EventType::kEos;
  GRAPH_EXPECT_TRUE(graph::ValidateEvent(eos).IsOk());
  GRAPH_EXPECT_TRUE(graph::IsTerminalEvent(eos));
  graph::Event caps;
  caps.type = graph::EventType::kCaps;
  caps.fields.emplace("format", "audio/x-raw");
  GRAPH_EXPECT_TRUE(graph::ValidateEvent(caps).IsOk());
  GRAPH_EXPECT_FALSE(graph::IsTerminalEvent(caps));
}
}   // namespace

int main()
{
  return graph::test::Run("model/parameter-buffer-event", &ModelContracts);
}
