#ifndef GRAPH_MODEL_PARAMETER_H_
#define GRAPH_MODEL_PARAMETER_H_
#include <cstdint>
#include <map>
#include <string>
#include <variant>
#include <vector>

namespace graph {
class ParameterValue;
using ParameterArray  = std::vector<ParameterValue>;
using ParameterObject = std::map<std::string, ParameterValue>;
using ParameterMap    = ParameterObject;

class ParameterValue
{
public:
  using Bytes   = std::vector<std::uint8_t>;
  using Storage = std::variant<std::nullptr_t,
                               bool,
                               std::int64_t,
                               double,
                               std::string,
                               Bytes,
                               ParameterArray,
                               ParameterObject>;

  ParameterValue()
    : value_(nullptr)
  {}

  ParameterValue(std::nullptr_t value)
    : value_(value)
  {}

  ParameterValue(bool value)
    : value_(value)
  {}

  ParameterValue(std::int64_t value)
    : value_(value)
  {}

  ParameterValue(int value)
    : value_(static_cast<std::int64_t>(value))
  {}

  ParameterValue(double value)
    : value_(value)
  {}

  ParameterValue(const char* value)
    : value_(std::string(value))
  {}

  ParameterValue(std::string value)
    : value_(std::move(value))
  {}

  ParameterValue(Bytes value)
    : value_(std::move(value))
  {}

  ParameterValue(ParameterArray value)
    : value_(std::move(value))
  {}

  ParameterValue(ParameterObject value)
    : value_(std::move(value))
  {}

  const Storage& storage() const noexcept { return value_; }

  Storage& storage() noexcept { return value_; }

  template<typename T> bool Is() const
  {
    return std::holds_alternative<T>(value_);
  }

  template<typename T> const T* GetIf() const
  {
    return std::get_if<T>(&value_);
  }

private:
  Storage value_;
};
}   // namespace graph
#endif
