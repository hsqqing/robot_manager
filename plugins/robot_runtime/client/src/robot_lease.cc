#include "robot_client/robot_lease.h"

#include <algorithm>
#include <cstdio>
#include <stdexcept>

namespace robot_client {
RobotLease::RobotLease(RobotAdminClient& admin, std::string client_id,
                       int renew_ms, std::function<void(const Status&)> on_lost)
    : admin_(admin), client_id_(std::move(client_id)), renew_interval_(renew_ms),
      on_lost_(std::move(on_lost))
{
  if (renew_ms < 1)
    throw std::invalid_argument("invalid lease renewal interval");
}

RobotLease::~RobotLease()
{
  try {
    const auto status = Release();
    if (!status.IsOk())
      std::fprintf(stderr, "robot lease cleanup: %s [%s:%d]\n",
                   status.Message().c_str(), __FILE__, __LINE__);
  } catch (...) {
    // Release stops and joins renewal before making the release RPC.
    std::fprintf(stderr, "robot lease cleanup threw during destruction [%s:%d]\n",
                 __FILE__, __LINE__);
  }
}

void RobotLease::SetExpiry(Clock::time_point requested_at,
                           const robot::v1::ControlLease& lease)
{
  // The server chooses the TTL. Count from the start of the RPC to avoid
  // treating transport latency as additional lease lifetime.
  const auto remaining = std::chrono::milliseconds(lease.expires_in_ms());
  expires_at_ = requested_at + remaining;
  renew_at_ = requested_at + std::min(renew_interval_, remaining / 3);
}

Status RobotLease::Acquire()
{
  std::unique_lock<std::mutex> lock(mutex_);
  if (thread_.joinable() || !lease_id_.empty())
    return Status::Error(StatusCode::kAlreadyExists, "lease already acquired");
  const auto requested_at = Clock::now();
  auto reply = admin_.AcquireLease(client_id_);
  if (!reply.ok())
    return reply.status();
  lease_id_ = reply->lease_id();
  SetExpiry(requested_at, reply.value());
  if (expires_at_ <= Clock::now()) {
    std::string id;
    id.swap(lease_id_);
    lock.unlock();
    auto release = admin_.ReleaseLease(client_id_, id);
    if (!release.IsOk())
      return release;
    return Status::Error(StatusCode::kDeadlineExceeded,
                         "control lease expired during acquisition");
  }
  running_ = true;
  thread_ = std::thread([this] { RenewLoop(); });
  return Status::Ok();
}

void RobotLease::RenewLoop()
{
  std::unique_lock<std::mutex> lock(mutex_);
  while (!wake_.wait_until(lock, renew_at_, [this] { return !running_; })) {
    const auto requested_at = Clock::now();
    const auto id = lease_id_;
    lock.unlock();
    auto reply = admin_.RenewLease(client_id_, id);
    lock.lock();
    if (reply.ok())
      SetExpiry(requested_at, reply.value());
    if (!reply.ok() || expires_at_ <= Clock::now()) {
      running_ = false;
      lock.unlock();
      if (on_lost_)
        on_lost_(reply.ok() ? Status::Error(StatusCode::kDeadlineExceeded,
                                            "control lease expired during renewal")
                            : reply.status());
      return;
    }
  }
}

Status RobotLease::Release()
{
  {
    std::lock_guard<std::mutex> lock(mutex_);
    running_ = false;
    wake_.notify_all();
  }
  if (thread_.joinable())
    thread_.join();
  std::string id;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    id.swap(lease_id_);
  }
  return id.empty() ? Status::Ok() : admin_.ReleaseLease(client_id_, id);
}

std::string RobotLease::id() const
{
  std::lock_guard<std::mutex> lock(mutex_);
  return lease_id_;
}

bool RobotLease::valid() const
{
  std::lock_guard<std::mutex> lock(mutex_);
  return running_ && Clock::now() < expires_at_;
}
}  // namespace robot_client
