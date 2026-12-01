#ifndef GRAPH_MODEL_BUFFER_H_
#define GRAPH_MODEL_BUFFER_H_

#include "graph/model/parameter.h"

#include <any>
#include <cstdint>
#include <memory>
#include <string>

namespace graph {

using PortId     = std::uint32_t;
using EdgeId     = std::uint64_t;
using ProducerId = std::uint64_t;

constexpr PortId     kInvalidPortId     = 0;
constexpr EdgeId     kInvalidEdgeId     = 0;
constexpr ProducerId kInvalidProducerId = 0;

// Reference-counted, immutable business data passed between nodes. Routing
// information (port and edge ids) belongs to QueueItem, not to Buffer.
struct Buffer
{
  std::string   type_id;
  std::uint32_t schema_version = 0;
  std::string   stream_id;
  std::string   trace_id;
  std::uint64_t sequence     = 0;
  std::int64_t  timestamp_ns = 0;
  std::int64_t  duration_ns  = 0;
  ParameterMap  metadata;
  std::any      payload;
};

using BufferPtr = std::shared_ptr<const Buffer>;

inline BufferPtr MakeBuffer(Buffer buffer)
{
  return std::make_shared<const Buffer>(std::move(buffer));
}

}   // namespace graph

#endif   // GRAPH_MODEL_BUFFER_H_
