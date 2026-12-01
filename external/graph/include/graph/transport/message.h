#ifndef GRAPH_TRANSPORT_MESSAGE_H_
#define GRAPH_TRANSPORT_MESSAGE_H_

#include "graph/common/status.h"
#include "graph/model/buffer.h"

#include <cstdint>
#include <string>

namespace graph {

enum class MessageType : std::uint8_t
{
  kStateChanged,
  kError,
  kWarning,
  kEos,
  kNodeStarted,
  kNodeStopped,
  kApplication
};

// Out-of-band observability and application notification. Messages never
// enter a node input queue and never participate in graph backpressure.
struct Message
{
  MessageType  type = MessageType::kApplication;
  std::string  topic;
  std::string  graph_id;
  std::string  node_id;
  std::string  trace_id;
  Status       status = Status::Ok();
  ParameterMap attributes;
  BufferPtr    payload;
};

}   // namespace graph

#endif   // GRAPH_TRANSPORT_MESSAGE_H_
