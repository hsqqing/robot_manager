#pragma once

#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

namespace robot_client {
// Stable device protocol status codes. This library has no workflow dependency.
enum class StatusCode {
  kOk                 = 0,
  kInvalidArgument    = 1,
  kNotFound           = 2,
  kAlreadyExists      = 3,
  kFailedPrecondition = 4,
  kDeadlineExceeded   = 5,
  kCancelled          = 6,
  kAborted            = 7,
  kUnavailable        = 8,
  kResourceExhausted  = 9,
  kPermissionDenied   = 10,
  kDeviceError        = 11,
  kSafetyViolation    = 12,
  kPluginError        = 13,
  kUnknownOutcome     = 14,
  kRecoveryRequired   = 15,
  kInternal           = 16,
  kClosed             = 17
};
class Status
{
public:
  static Status Ok()
  {
    return {};
  }
  static Status Error(StatusCode code, std::string message, int vendor_code = 0)
  {
    Status s;
    s.code_        = code;
    s.message_     = std::move(message);
    s.vendor_code_ = vendor_code;
    return s;
  }
  bool IsOk() const noexcept
  {
    return code_ == StatusCode::kOk;
  }
  StatusCode Code() const noexcept
  {
    return code_;
  }
  const std::string& Message() const noexcept
  {
    return message_;
  }
  int VendorCode() const noexcept
  {
    return vendor_code_;
  }

private:
  StatusCode  code_ = StatusCode::kOk;
  std::string message_;
  int         vendor_code_ = 0;
};
template <class T>
class [[nodiscard]] StatusOr
{
public:
  StatusOr(T value) : value_(std::move(value)) {}
  StatusOr(Status status) : status_(std::move(status))
  {
    if (status_.IsOk())
      status_ = Status::Error(StatusCode::kInternal, "missing result");
  }
  bool ok() const noexcept
  {
    return value_.has_value();
  }
  const Status& status() const noexcept
  {
    return status_;
  }
  T& value() &
  {
    return value_.value();
  }
  const T& value() const&
  {
    return value_.value();
  }
  T&& value() &&
  {
    return std::move(value_).value();
  }
  T* operator->()
  {
    return &value();
  }
  const T* operator->() const
  {
    return &value();
  }
  T& operator*()
  {
    return value();
  }
  const T& operator*() const
  {
    return value();
  }

private:
  std::optional<T> value_;
  Status           status_;
};
}  // namespace robot_client
