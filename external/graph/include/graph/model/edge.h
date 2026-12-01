#ifndef GRAPH_MODEL_EDGE_H_
#define GRAPH_MODEL_EDGE_H_
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace graph {

enum class Backpressure : std::uint8_t
{
  kBlock,
  kDropNewest,
  kDropOldest,
  kLatest,
  kFail
};

struct Caps
{
  std::vector<std::string> types;

  bool operator==(const Caps& other) const { return types == other.types; }
};

struct PortRef
{
  std::string node_id;
  std::string port_id;
};

struct QueueSpec
{
  std::size_t  capacity     = 1024;
  Backpressure backpressure = Backpressure::kBlock;
};

// A logical pad-to-pad link. QueueSpec configures its runtime transport but is
// not itself the edge.
struct EdgeSpec
{
  PortRef   source;
  PortRef   target;
  Caps      caps;
  QueueSpec queue;
};

}   // namespace graph
#endif
