#pragma once
#include "robot_client/rpc/status.h"

#include <grpcpp/grpcpp.h>
namespace robot_client {
inline StatusCode RpcStatusCode(int wire_code)
{
  using C = StatusCode;
  switch (wire_code) {
    case grpc::StatusCode::OK: return C::kOk;
    case grpc::StatusCode::CANCELLED: return C::kCancelled;
    case grpc::StatusCode::INVALID_ARGUMENT: return C::kInvalidArgument;
    case grpc::StatusCode::DEADLINE_EXCEEDED: return C::kDeadlineExceeded;
    case grpc::StatusCode::NOT_FOUND: return C::kNotFound;
    case grpc::StatusCode::ALREADY_EXISTS: return C::kAlreadyExists;
    case grpc::StatusCode::PERMISSION_DENIED:
    case grpc::StatusCode::UNAUTHENTICATED: return C::kPermissionDenied;
    case grpc::StatusCode::RESOURCE_EXHAUSTED: return C::kResourceExhausted;
    case grpc::StatusCode::FAILED_PRECONDITION: return C::kFailedPrecondition;
    case grpc::StatusCode::ABORTED: return C::kAborted;
    case grpc::StatusCode::OUT_OF_RANGE: return C::kInvalidArgument;
    case grpc::StatusCode::UNAVAILABLE: return C::kUnavailable;
    default: return C::kInternal;
  }
}

inline Status RpcStatus(const grpc::Status& status)
{
  return status.ok() ? Status::Ok()
                     : Status::Error(RpcStatusCode(status.error_code()), status.error_message());
}
}  // namespace robot_client
