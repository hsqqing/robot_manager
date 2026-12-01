#include "robot_client/rpc/grpc_pool.h"

#include <cstdlib>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <stdexcept>

namespace robot_client {
namespace {

std::string ReadPem(const char* path, const char* setting) {
  if (!path || !*path) {
    throw std::invalid_argument(std::string("missing TLS setting ") + setting);
  }
  std::ifstream file(path, std::ios::binary);
  std::ostringstream content;
  if (!file || !(content << file.rdbuf()) || file.bad()) {
    throw std::invalid_argument(std::string("cannot read PEM file for ") + setting);
  }
  return content.str();
}

std::shared_ptr<grpc::ChannelCredentials> Credentials() {
  const char* ca = std::getenv("ROBOT_GRPC_CA_FILE");
  const char* cert = std::getenv("ROBOT_GRPC_CLIENT_CERT_FILE");
  const char* key = std::getenv("ROBOT_GRPC_CLIENT_KEY_FILE");
  if (!ca && !cert && !key) {
    return grpc::InsecureChannelCredentials();
  }
  grpc::SslCredentialsOptions options;
  options.pem_root_certs = ReadPem(ca, "ROBOT_GRPC_CA_FILE");
  options.pem_cert_chain = ReadPem(cert, "ROBOT_GRPC_CLIENT_CERT_FILE");
  options.pem_private_key = ReadPem(key, "ROBOT_GRPC_CLIENT_KEY_FILE");
  return grpc::SslCredentials(options);
}

}  // namespace

std::shared_ptr<grpc::Channel> GrpcPool::Get(const std::string& endpoint) {
  static std::mutex mutex;
  static std::map<std::string, std::weak_ptr<grpc::Channel>> channels;
  std::lock_guard<std::mutex> lock(mutex);
  auto& entry = channels[endpoint];
  auto channel = entry.lock();
  if (!channel) {
    channel = grpc::CreateChannel(endpoint, Credentials());
    entry = channel;
  }
  return channel;
}

}  // namespace robot_client
