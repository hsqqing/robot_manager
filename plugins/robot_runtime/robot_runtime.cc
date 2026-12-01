#include "robot_runtime.h"

#include "robot_client/robot_session.h"
#include "status_mapping.h"

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <map>
#include <mutex>
#include <new>
#include <stdexcept>
#include <utility>

namespace hf_nodes {
namespace {

using Key = std::pair<std::string, std::string>;
using robot_client::RobotSession;
using robot_client::Status;
using robot_client::StatusCode;

struct SessionEntry
{
  explicit SessionEntry(robot_client::RobotSessionConfig config)
      : robot(std::move(config)) {}

  RobotSession robot;
  std::size_t users = 0;
  std::size_t paused_users = 0;
  bool held = false;
};

struct SessionSlot
{
  std::mutex mutex;
  std::shared_ptr<SessionEntry> entry;
};

struct SessionPool
{
  std::mutex mutex;
  std::map<Key, std::weak_ptr<SessionSlot>> sessions;
  std::atomic<std::uint64_t> next_client{0};
};

SessionPool& Pool()
{
  static SessionPool pool;
  return pool;
}

std::shared_ptr<SessionSlot> FindSlot(const Key& key)
{
  auto& pool = Pool();
  std::lock_guard<std::mutex> lock(pool.mutex);
  for (auto it = pool.sessions.begin(); it != pool.sessions.end();) {
    if (it->second.expired()) it = pool.sessions.erase(it);
    else ++it;
  }
  const auto found = pool.sessions.find(key);
  if (found != pool.sessions.end()) {
    if (auto slot = found->second.lock()) return slot;
  }
  auto slot = std::make_shared<SessionSlot>();
  pool.sessions[key] = slot;
  return slot;
}

Status Closed()
{
  return Status::Error(StatusCode::kClosed, "robot session handle is released");
}

Status Invoke(RobotSession& session, Status (RobotSession::*operation)())
{
  try {
    return (session.*operation)();
  }
  catch (const std::exception& error) {
    return Status::Error(StatusCode::kInternal, error.what());
  }
  catch (...) {
    return Status::Error(StatusCode::kInternal, "robot session operation threw");
  }
}

void ReportCleanup(const char* message) noexcept
{
  std::fputs("robot session cleanup: ", stderr);
  std::fputs(message, stderr);
  std::fputc('\n', stderr);
}

}  // namespace

struct RobotSessionHandle::Impl
{
  std::shared_ptr<SessionSlot> slot;
  std::shared_ptr<SessionEntry> entry;
  bool active = false;
  bool paused = false;
  Status release_result;
};

RobotSessionHandle::RobotSessionHandle(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

RobotSessionHandle::~RobotSessionHandle()
{
  if (!impl_->active) return;
  try {
    const auto status = Release();
    if (!status.IsOk()) ReportCleanup(status.Message().c_str());
  }
  catch (const std::exception& error) {
    ReportCleanup(error.what());
  }
  catch (...) {
    ReportCleanup("release threw during node destruction");
  }
}

const robot_client::RobotSessionConfig& RobotSessionHandle::config() const
{
  return impl_->entry->robot.config();
}

std::string RobotSessionHandle::lease_id() const
{
  std::lock_guard<std::mutex> lock(impl_->slot->mutex);
  return impl_->active ? impl_->entry->robot.lease_id() : std::string();
}

Status RobotSessionHandle::Pause()
{
  std::lock_guard<std::mutex> lock(impl_->slot->mutex);
  if (!impl_->active) return Closed();
  auto& entry = *impl_->entry;
  auto status = entry.robot.Check();
  if (!status.IsOk() || impl_->paused) return status;
  if (!entry.held) {
    status = Invoke(entry.robot, &RobotSession::Hold);
    if (!status.IsOk()) return status;
    entry.held = true;
  }
  ++entry.paused_users;
  impl_->paused = true;
  return Status::Ok();
}

Status RobotSessionHandle::Resume()
{
  std::lock_guard<std::mutex> lock(impl_->slot->mutex);
  if (!impl_->active) return Closed();
  auto& entry = *impl_->entry;
  auto status = entry.robot.Check();
  if (!status.IsOk()) return status;
  const auto remaining = entry.paused_users - (impl_->paused ? 1 : 0);
  if (remaining == 0 && entry.held) {
    status = Invoke(entry.robot, &RobotSession::Resume);
    if (!status.IsOk()) return status;
    entry.held = false;
  }
  entry.paused_users = remaining;
  impl_->paused = false;
  return Status::Ok();
}

Status RobotSessionHandle::Stop()
{
  std::lock_guard<std::mutex> lock(impl_->slot->mutex);
  if (!impl_->active) return Closed();
  return Invoke(impl_->entry->robot, &RobotSession::Stop);
}

Status RobotSessionHandle::Release()
{
  std::lock_guard<std::mutex> lock(impl_->slot->mutex);
  if (!impl_->active) return impl_->release_result;
  auto& entry = *impl_->entry;
  impl_->active = false;
  --entry.users;
  if (impl_->paused) {
    --entry.paused_users;
    impl_->paused = false;
  }
  if (entry.users == 0) {
    impl_->release_result = Invoke(entry.robot, &RobotSession::Close);
    // Serialize Close with the next acquisition for this resource only.
    // Every active handle keeps its slot alive until cleanup has completed.
    impl_->slot->entry.reset();
    entry.held = false;
  }
  else if (entry.paused_users == 0 && entry.held) {
    impl_->release_result = Invoke(entry.robot, &RobotSession::Resume);
    if (impl_->release_result.IsOk()) entry.held = false;
  }
  return impl_->release_result;
}

graph::StatusOr<std::shared_ptr<RobotSessionHandle>>
AcquireRobotSession(const std::string& resource,
                    robot_client::RobotSessionConfig config)
{
  try {
    if (resource.empty() || config.endpoint.empty() || config.robot_id.empty())
      return graph::Status::Error(graph::StatusCode::kInvalidArgument,
                                  "robot resource, endpoint and robot_id are required");

    // Allocate the handle before opening or publishing a session. An allocation
    // failure then cannot leave a session in the pool without a user.
    auto handle = std::shared_ptr<RobotSessionHandle>(
      new RobotSessionHandle(std::make_unique<RobotSessionHandle::Impl>()));
    const Key key{resource, config.endpoint};
    auto slot = FindSlot(key);
    std::lock_guard<std::mutex> lock(slot->mutex);
    if (slot->entry) {
      const auto& existing = slot->entry->robot.config();
      if (existing.robot_id != config.robot_id ||
          existing.ttl_ms != config.ttl_ms || existing.renew_ms != config.renew_ms)
        return graph::Status::Error(graph::StatusCode::kInvalidArgument,
                                    "conflicting robot identity or lease options for resource " + resource);
      const auto status = slot->entry->robot.Check();
      if (!status.IsOk()) return ToGraph(status);
    }
    else {
      const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
      config.client_id = "robot-plugin-" + std::to_string(getpid()) + "-" +
                         std::to_string(now) + "-" +
                         std::to_string(Pool().next_client.fetch_add(1, std::memory_order_relaxed));
      auto entry = std::make_shared<SessionEntry>(std::move(config));
      const auto status = Invoke(entry->robot, &RobotSession::Open);
      if (!status.IsOk()) return ToGraph(status);
      slot->entry = std::move(entry);
    }
    handle->impl_->slot = slot;
    handle->impl_->entry = slot->entry;
    ++slot->entry->users;
    handle->impl_->active = true;
    return handle;
  }
  catch (const std::invalid_argument& error) {
    return graph::Status::Error(graph::StatusCode::kInvalidArgument, error.what());
  }
  catch (const std::bad_alloc&) {
    return graph::Status::Error(graph::StatusCode::kResourceExhausted,
                                "robot session allocation failed");
  }
  catch (const std::exception& error) {
    return graph::Status::Error(graph::StatusCode::kInternal, error.what());
  }
}

}  // namespace hf_nodes
