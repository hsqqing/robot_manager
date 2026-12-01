#ifndef GRAPH_COMMON_DEADLINE_H_
#define GRAPH_COMMON_DEADLINE_H_

#include <chrono>

namespace graph {
using Deadline = std::chrono::steady_clock::time_point;
}   // namespace graph

#endif   // GRAPH_COMMON_DEADLINE_H_
