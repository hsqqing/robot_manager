#pragma once
#include <grpcpp/grpcpp.h>
#include <memory>
#include <string>
namespace robot_client {
class GrpcPool
{
public:
  static std::shared_ptr<grpc::Channel> Get(const std::string& endpoint);
};
}  // namespace robot_client
