#pragma once
#include "robot_client/robot_admin_client.h"

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

namespace robot_client {
class RobotLease
{
public:
  RobotLease(RobotAdminClient& admin, std::string client_id, int renew_ms,
             std::function<void(const Status&)> on_lost = {});
  ~RobotLease();
  Status      Acquire();
  Status      Release();
  std::string id() const;
  bool        valid() const;

private:
  using Clock = std::chrono::steady_clock;
  void SetExpiry(Clock::time_point requested_at, const robot::v1::ControlLease&);
  void RenewLoop();

  RobotAdminClient& admin_;
  std::string client_id_, lease_id_;
  std::chrono::milliseconds renew_interval_;
  Clock::time_point renew_at_, expires_at_;
  std::function<void(const Status&)> on_lost_;
  mutable std::mutex mutex_;
  std::condition_variable wake_;
  bool running_ = false;
  std::thread thread_;
};
}  // namespace robot_client
