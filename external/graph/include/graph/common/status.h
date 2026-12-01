#ifndef GRAPH_COMMON_STATUS_H_
#define GRAPH_COMMON_STATUS_H_

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace graph {

enum class StatusCode : std::int32_t
{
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
  kClosed             = 17,
};

enum class FailureClass : std::uint8_t
{
  kNone = 0,
  kRetryable,
  kNonRetryable,
  kUnknownOutcome,
  kSafetyCritical
};

struct StatusAttribute
{
  std::string key;
  std::string value;
};

inline bool operator==(const StatusAttribute& left,
                       const StatusAttribute& right)
{
  return left.key == right.key && left.value == right.value;
}

class Status
{
public:
  Status() = default;

  static Status Ok() { return Status(); }

  static Status Error(StatusCode   code,
                      std::string  message,
                      FailureClass failure = FailureClass::kNonRetryable,
                      std::vector<StatusAttribute> details = {});

  bool IsOk() const noexcept { return code_ == StatusCode::kOk; }

  StatusCode Code() const noexcept { return code_; }

  FailureClass Failure() const noexcept { return failure_; }

  const std::string& Message() const noexcept { return message_; }

  const std::vector<StatusAttribute>& Details() const noexcept
  {
    return details_;
  }

private:
  StatusCode                   code_    = StatusCode::kOk;
  FailureClass                 failure_ = FailureClass::kNone;
  std::string                  message_;
  std::vector<StatusAttribute> details_;
};

inline Status Status::Error(StatusCode                   code,
                            std::string                  message,
                            FailureClass                 failure,
                            std::vector<StatusAttribute> details)
{
  if (code == StatusCode::kOk) return Status();
  Status s;
  s.code_    = code;
  s.failure_ = failure;
  s.message_ = std::move(message);
  s.details_ = std::move(details);
  return s;
}

inline bool operator==(const Status& left_status, const Status& right_status)
{
  return left_status.Code() == right_status.Code() &&
         left_status.Message() == right_status.Message() &&
         left_status.Failure() == right_status.Failure() &&
         left_status.Details() == right_status.Details();
}

inline bool operator!=(const Status& left_status, const Status& right_status)
{
  return !(left_status == right_status);
}

}   // namespace graph
#endif
