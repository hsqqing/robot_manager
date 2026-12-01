#pragma once

#include <cstdint>
#include <string_view>

namespace graph {

// Immutable application-provided interfaces scoped to a workflow. Interface
// layouts and version numbers belong to the application, not the graph SDK.
// Returned interfaces must be C-compatible for use across the plugin ABI and
// stay valid until the provider is destroyed. Resolve must be thread-safe.
class RuntimeServices
{
public:
  virtual ~RuntimeServices()                                        = default;
  virtual const void* Resolve(std::string_view name,
                              std::uint32_t    version) const noexcept = 0;
};

}   // namespace graph
