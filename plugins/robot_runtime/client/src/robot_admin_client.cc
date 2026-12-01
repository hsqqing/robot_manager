#include "robot_client/robot_admin_client.h"

#include "robot_client/rpc/rpc_status.h"

#include <chrono>
#include <utility>

namespace robot_client {
namespace {
void SetDeadline(grpc::ClientContext& context)
{
  context.set_deadline(std::chrono::system_clock::now() +
                       std::chrono::milliseconds(500));
}
}  // namespace

RobotAdminClient::RobotAdminClient(std::shared_ptr<grpc::Channel> channel,
                                   std::string robot_id)
    : stub_(robot::v1::RobotControlService::NewStub(std::move(channel))),
      robot_id_(std::move(robot_id))
{}

StatusOr<robot::v1::ControlLease>
RobotAdminClient::AcquireLease(const std::string& client_id)
{
  robot::v1::AcquireControlLeaseRequest request;
  request.set_robot_id(robot_id_);
  request.set_client_id(client_id);
  robot::v1::ControlLease reply;
  grpc::ClientContext context;
  SetDeadline(context);
  auto status = stub_->AcquireControlLease(&context, request, &reply);
  if (!status.ok())
    return RpcStatus(status);
  return reply;
}

StatusOr<robot::v1::ControlLease>
RobotAdminClient::RenewLease(const std::string& client_id, const std::string& lease_id)
{
  robot::v1::RenewControlLeaseRequest request;
  request.set_robot_id(robot_id_);
  request.set_client_id(client_id);
  request.set_lease_id(lease_id);
  robot::v1::ControlLease reply;
  grpc::ClientContext context;
  SetDeadline(context);
  auto status = stub_->RenewControlLease(&context, request, &reply);
  if (!status.ok())
    return RpcStatus(status);
  return reply;
}

Status RobotAdminClient::ReleaseLease(const std::string& client_id,
                                     const std::string& lease_id)
{
  robot::v1::ReleaseControlLeaseRequest request;
  request.set_robot_id(robot_id_);
  request.set_client_id(client_id);
  request.set_lease_id(lease_id);
  google::protobuf::Empty reply;
  grpc::ClientContext context;
  SetDeadline(context);
  return RpcStatus(stub_->ReleaseControlLease(&context, request, &reply));
}
}  // namespace robot_client
