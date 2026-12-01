#ifndef GRAPH_MODEL_EVENT_H_
#define GRAPH_MODEL_EVENT_H_

#include "graph/common/status.h"
#include "graph/model/parameter.h"

#include <cstdint>
#include <string>

namespace graph {

enum class EventType : std::uint8_t
{
  kEos,
  kFlushStart,
  kFlushStop,
  kCaps,
  kSegment,
  kSeek,
  kTag,
  kStreamStart,
  kCustom
};

// In-band stream control. Events travel over graph edges in stream order,
// while Message is out-of-band and travels over MessageBus.
struct Event
{
  EventType     type = EventType::kCustom;
  std::string   stream_id;
  std::uint64_t sequence     = 0;
  std::int64_t  timestamp_ns = 0;
  ParameterMap  fields;
};

inline bool IsTerminalEvent(const Event& event)
{
  return event.type == EventType::kEos;
}

inline Status ValidateEvent(const Event& event)
{
  if (event.type < EventType::kEos || event.type > EventType::kCustom)
    return Status::Error(StatusCode::kInvalidArgument, "event type is invalid");
  return Status::Ok();
}

}   // namespace graph

#endif   // GRAPH_MODEL_EVENT_H_
