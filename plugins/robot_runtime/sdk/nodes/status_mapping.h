#pragma once
#include "graph/common/status.h"
#include "robot_client/rpc/status.h"
namespace hf_nodes {
inline graph::Status ToGraph(const robot_client::Status& status)
{
  if (status.IsOk())
    return graph::Status::Ok();
  graph::StatusCode code = graph::StatusCode::kInternal;
  // Explicit translation: protocol and workflow enums may evolve independently.
  switch (status.Code()) {
    case robot_client::StatusCode::kOk: {
      code = graph::StatusCode::kOk;
      break;
    }
    case robot_client::StatusCode::kInvalidArgument: {
      code = graph::StatusCode::kInvalidArgument;
      break;
    }
    case robot_client::StatusCode::kNotFound: {
      code = graph::StatusCode::kNotFound;
      break;
    }
    case robot_client::StatusCode::kAlreadyExists: {
      code = graph::StatusCode::kAlreadyExists;
      break;
    }
    case robot_client::StatusCode::kFailedPrecondition: {
      code = graph::StatusCode::kFailedPrecondition;
      break;
    }
    case robot_client::StatusCode::kDeadlineExceeded: {
      code = graph::StatusCode::kDeadlineExceeded;
      break;
    }
    case robot_client::StatusCode::kCancelled: {
      code = graph::StatusCode::kCancelled;
      break;
    }
    case robot_client::StatusCode::kAborted: {
      code = graph::StatusCode::kAborted;
      break;
    }
    case robot_client::StatusCode::kUnavailable: {
      code = graph::StatusCode::kUnavailable;
      break;
    }
    case robot_client::StatusCode::kResourceExhausted: {
      code = graph::StatusCode::kResourceExhausted;
      break;
    }
    case robot_client::StatusCode::kPermissionDenied: {
      code = graph::StatusCode::kPermissionDenied;
      break;
    }
    case robot_client::StatusCode::kDeviceError: {
      code = graph::StatusCode::kDeviceError;
      break;
    }
    case robot_client::StatusCode::kSafetyViolation: {
      code = graph::StatusCode::kSafetyViolation;
      break;
    }
    case robot_client::StatusCode::kPluginError: {
      code = graph::StatusCode::kPluginError;
      break;
    }
    case robot_client::StatusCode::kUnknownOutcome: {
      code = graph::StatusCode::kUnknownOutcome;
      break;
    }
    case robot_client::StatusCode::kRecoveryRequired: {
      code = graph::StatusCode::kRecoveryRequired;
      break;
    }
    case robot_client::StatusCode::kInternal: {
      code = graph::StatusCode::kInternal;
      break;
    }
    case robot_client::StatusCode::kClosed: {
      code = graph::StatusCode::kClosed;
      break;
    }
  }
  return graph::Status::Error(
    code, status.Message(), graph::FailureClass::kNonRetryable,
    {{"vendor_code", std::to_string(status.VendorCode())}});
}
}  // namespace hf_nodes
