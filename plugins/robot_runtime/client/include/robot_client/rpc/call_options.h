#pragma once
#include <chrono>
#include <functional>

namespace robot_client {
using Deadline    = std::chrono::steady_clock::time_point;
using CancelCheck = std::function<bool()>;
struct CallOptions
{
  Deadline    deadline = Deadline::max();
  CancelCheck cancelled;
};
}  // namespace robot_client
