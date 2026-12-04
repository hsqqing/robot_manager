#include "robot_client/robot_session.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

namespace robot_client {
namespace {
Status OpenStep(const char* step, Status result)
{
  if (result.IsOk())
    return result;
  const std::string prefix = std::string(step) + ": ";
  if (result.Message().compare(0, prefix.size(), prefix) == 0)
    return result;
  return Status::Error(result.Code(), prefix + result.Message(), result.VendorCode());
}

Status WithCleanup(Status result, const Status& cleanup)
{
  if (cleanup.IsOk())
    return result;
  if (result.IsOk())
    return cleanup;
  return Status::Error(result.Code(),
                       result.Message() + "; cleanup: " + cleanup.Message(),
                       result.VendorCode());
}

// Command completion and the server's published snapshot advance independently.
Status WaitForControlState(RobotClient& client, bool require_power,
                           Deadline deadline)
{
  client.SetDeadline(deadline);
  for (;;) {
    auto state = client.ReadState();
    if (!state.ok())
      return state.status();
    if (state->connected() && !state->state_stale() && state->api_control() &&
        (!require_power || state->servo_on()))
      return Status::Ok();
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline)
      return Status::Error(StatusCode::kDeadlineExceeded,
                           "timed out waiting for robot controller state");
    std::this_thread::sleep_until(
      std::min(deadline, now + std::chrono::milliseconds(10)));
  }
}
}  // namespace

RobotSession::RobotSession(RobotSessionConfig config)
    : config_(std::move(config)), channel_(GrpcPool::Get(config_.endpoint)),
      admin_(channel_, config_.robot_id),
      lease_(admin_, config_.client_id, config_.renew_ms, [this](const Status&) {
        std::lock_guard<std::mutex> lock(client_mutex_);
        if (session_client_)
          session_client_->InvalidateExecution();
      })
{
  if (config_.endpoint.empty() || config_.client_id.empty() ||
      config_.robot_id.empty() ||
      config_.ttl_ms < 300 || config_.ttl_ms > 60000 ||
      config_.renew_ms < 10 || config_.renew_ms > config_.ttl_ms / 3 ||
      config_.move_timeout_ms < 1 || config_.move_timeout_ms > 3600000 ||
      config_.io_timeout_ms < 1 || config_.io_timeout_ms > 5000)
    throw std::invalid_argument("invalid robot session configuration");
}

RobotSession::~RobotSession()
{
  try {
    const auto status = Close();
    if (!status.IsOk())
      std::fprintf(stderr, "robot session cleanup: %s [%s:%d]\n",
                   status.Message().c_str(), __FILE__, __LINE__);
  } catch (...) {
    // RobotLease is destroyed before session_client_, so its destructor still
    // joins the renewal thread while the loss callback's target is alive.
    std::fprintf(stderr, "robot session cleanup threw during destruction [%s:%d]\n",
                 __FILE__, __LINE__);
  }
}

Status RobotSession::Open()
{
  auto result = OpenStep("AcquireControlLease", lease_.Acquire());
  if (!result.IsOk())
    return result;
  {
    // A very short lease can expire before its execution context is published.
    // Serialize publication with the loss callback and check ownership again.
    std::lock_guard<std::mutex> lock(client_mutex_);
    session_client_ = CreateClient();
    result = Check();
    if (!result.IsOk())
      session_client_->InvalidateExecution();
  }
  auto& client = *session_client_;
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(config_.move_timeout_ms);
  client.SetDeadline(deadline);
  if (result.IsOk())
    result = OpenStep("AcquireApiControl", client.AcquireControl(deadline));
  if (result.IsOk())
    result = OpenStep("wait for API control",
                      WaitForControlState(client, false, deadline));
  if (result.IsOk())
    result = OpenStep("PowerOn", client.PowerOn(deadline));
  if (result.IsOk())
    result = OpenStep("wait for servo power",
                      WaitForControlState(client, true, deadline));
  client.SetDeadline(Deadline::max());
  if (!result.IsOk()) {
    // Even a timed-out request may have taken control. Undo a partial
    // acquisition only while this session can still act on the controller.
    client.CloseExecution();
    if (lease_.valid()) {
      const auto cleanup_deadline = std::chrono::steady_clock::now() +
                                    std::chrono::milliseconds(config_.move_timeout_ms);
      result = WithCleanup(result, OpenStep("ReleaseApiControl", client.ReleaseControl(cleanup_deadline)));
    }
    result = WithCleanup(result, OpenStep("ReleaseControlLease", lease_.Release()));
    session_client_.reset();
    return result;
  }
  return Status::Ok();
}

Status RobotSession::Check() const
{
  return lease_.valid() ? Status::Ok() :
    Status::Error(StatusCode::kUnavailable, "robot lease is no longer valid");
}

Status RobotSession::Hold()
{
  auto status = Check();
  return status.IsOk() ? CreateClient()->SetSessionPaused(true) : status;
}

Status RobotSession::Resume()
{
  auto status = Check();
  return status.IsOk() ? CreateClient()->SetSessionPaused(false) : status;
}

Status RobotSession::Stop()
{
  // The server also permits stop without a lease. A former owner must not
  // interrupt a later session.
  return lease_.valid() ? CreateClient()->Stop(0) : Status::Ok();
}

Status RobotSession::Close()
{
  Status result;
  if (session_client_) {
    session_client_->CloseExecution();
    if (lease_.valid()) {
      result = session_client_->Stop(0);
      if (result.IsOk())
        result = session_client_->ReleaseControl();
    }
  }
  // Release joins the renewal thread before its callback target is destroyed.
  result = WithCleanup(result, lease_.Release());
  session_client_.reset();
  return result;
}

std::unique_ptr<RobotClient> RobotSession::CreateClient() const
{
  return std::make_unique<RobotClient>(channel_, config_.client_id, lease_.id(),
                                       config_.move_timeout_ms,
                                       config_.io_timeout_ms, config_.robot_id);
}
}  // namespace robot_client
