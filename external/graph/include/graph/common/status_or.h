#ifndef GRAPH_COMMON_STATUS_OR_H_
#define GRAPH_COMMON_STATUS_OR_H_

#include "graph/common/status.h"
#include <cassert>
#include <optional>
#include <type_traits>
#include <utility>

namespace graph {

template<typename T> class [[nodiscard]] StatusOr
{
public:
  StatusOr(const T& value)
    : value_(value)
    , ok_(true)
  {}

  StatusOr(T&& value)
    : value_(std::move(value))
    , ok_(true)
  {}

  StatusOr(const Status& status)
    : status_(status)
    , ok_(false)
  {
    if (status.IsOk())
      status_ = Status::Error(StatusCode::kInternal,
                              "StatusOr cannot contain OK without a value");
  }

  StatusOr(Status&& status)
    : status_(std::move(status))
    , ok_(false)
  {
    if (status_.IsOk())
      status_ = Status::Error(StatusCode::kInternal,
                              "StatusOr cannot contain OK without a value");
  }

  bool ok() const noexcept { return ok_; }

  const Status& status() const noexcept { return ok_ ? OkStatus() : status_; }

  T& value() &
  {
    assert(ok_);
    return *value_;
  }

  const T& value() const&
  {
    assert(ok_);
    return *value_;
  }

  T&& value() &&
  {
    assert(ok_);
    return std::move(*value_);
  }

  T* operator->()
  {
    assert(ok_);
    return &*value_;
  }

  const T* operator->() const
  {
    assert(ok_);
    return &*value_;
  }

  T& operator*()
  {
    assert(ok_);
    return *value_;
  }

  const T& operator*() const
  {
    assert(ok_);
    return *value_;
  }

private:
  static const Status& OkStatus()
  {
    static const Status s;
    return s;
  }

  std::optional<T> value_;
  Status           status_;
  bool             ok_ = false;
};

template<> class [[nodiscard]] StatusOr<void>
{
public:
  StatusOr()
    : status_(Status::Ok())
  {}

  StatusOr(Status status)
    : status_(std::move(status))
  {}

  bool ok() const noexcept { return status_.IsOk(); }

  const Status& status() const noexcept { return status_; }

  void value() const { assert(ok()); }

private:
  Status status_;
};

}   // namespace graph
#endif
