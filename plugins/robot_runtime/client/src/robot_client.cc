#include "robot_client/robot_client.h"
#include "robot_client/rpc/rpc_status.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <random>
#include <thread>
#include <type_traits>
#include <vector>

namespace robot_client {
namespace p = robot::v1;

// Shared by clients created for the same live lease, including the runtime's
// lifecycle client. Only command admission is serialized. Polling an active
// motion leaves the controller available to hold, resume and stop.
struct LeaseExecution
{
  std::mutex mutex;
  std::condition_variable changed;
  bool admitting = false;
  bool motion_active = false;
  bool paused = false;
  bool session_paused = false;
  bool recovery_required = false;
  bool closed = false;
  bool lost = false;
  unsigned waiting_stops = 0;
  std::atomic<std::uint64_t> stop_generation{0};
  // Admission owns replacement; the active motion may clear its ID when it
  // observes successful completion while a control RPC owns admission.
  std::atomic<std::uint64_t> last_motion{0};
  // Only the current admission owner reads or changes unknown_motion.
  bool unknown_motion = false;
  std::atomic<bool> running_program{false};

  Status CheckTransition()
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (closed || waiting_stops)
      return Status::Error(StatusCode::kCancelled, "robot pause/resume interrupted by stop");
    return Status::Ok();
  }
};
namespace {
using Clock = std::chrono::steady_clock;
using Milliseconds = std::chrono::milliseconds;

std::string CommandKey()
{
  static const std::string prefix = [] {
    std::random_device random;
    return "node-" + std::to_string(random()) + "-" + std::to_string(random()) + "-";
  }();
  static std::atomic<std::uint64_t> sequence{0};
  return prefix + std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));
}

std::shared_ptr<LeaseExecution> SharedExecution(const std::shared_ptr<grpc::Channel>& channel,
                                               const std::string& robot_id,
                                               const std::string& lease)
{
  struct Entry
  {
    std::weak_ptr<grpc::Channel> channel;
    std::string robot_id, lease;
    std::weak_ptr<LeaseExecution> execution;
  };
  static std::mutex mutex;
  static std::vector<Entry> entries;
  std::lock_guard<std::mutex> lock(mutex);
  for (auto it = entries.begin(); it != entries.end();) {
    auto state = it->execution.lock();
    if (!state) {
      it = entries.erase(it);
      continue;
    }
    if (it->channel.lock() == channel && it->robot_id == robot_id && it->lease == lease)
      return state;
    ++it;
  }
  auto state = std::make_shared<LeaseExecution>();
  entries.push_back({channel, robot_id, lease, state});
  return state;
}

class Admission
{
public:
  explicit Admission(LeaseExecution& state) : state_(state) {}
  ~Admission()
  {
    Release();
    if (motion_) {
      {
        std::lock_guard<std::mutex> lock(state_.mutex);
        state_.motion_active = false;
      }
      state_.changed.notify_all();
    }
  }

  enum Kind { kWrite, kMotion, kPauseOrResume, kStopOrRelease, kCleanup };

  Status Enter(Kind kind, const CancelCheck& cancelled, Deadline deadline)
  {
    const bool priority = kind == kStopOrRelease || kind == kCleanup;
    std::unique_lock<std::mutex> lock(state_.mutex);
    priority_ = priority;
    if (priority_)
      ++state_.waiting_stops;
    for (;;) {
      if (state_.lost || (state_.closed && kind != kCleanup))
        return Status::Error(StatusCode::kFailedPrecondition, "robot lease closed");
      if (state_.recovery_required && (kind == kWrite || kind == kMotion))
        return Status::Error(StatusCode::kRecoveryRequired,
                             "robot motion requires confirmed stop or session recovery");
      if (cancelled && cancelled())
        return Status::Error(StatusCode::kCancelled, "robot command cancelled");
      const auto now = Clock::now();
      if (now >= deadline)
        return Status::Error(StatusCode::kDeadlineExceeded, "command budget exhausted");
      if (!state_.admitting && (priority || !state_.waiting_stops) &&
          ((kind != kWrite && kind != kMotion) ||
           (!state_.paused && !state_.session_paused)) &&
          (kind != kMotion || !state_.motion_active)) {
        state_.admitting = owned_ = true;
        if (kind == kMotion) state_.motion_active = motion_ = true;
        return Status::Ok();
      }
      state_.changed.wait_until(lock, cancelled ? std::min(deadline, now + Milliseconds(5))
                                                : deadline);
    }
  }

  void SetPaused(bool paused)
  {
    std::lock_guard<std::mutex> lock(state_.mutex);
    state_.paused = paused;
  }

  void Release()
  {
    if (!owned_ && !priority_)
      return;
    {
      std::lock_guard<std::mutex> lock(state_.mutex);
      if (priority_) {
        --state_.waiting_stops;
        priority_ = false;
      }
      if (owned_)
        state_.admitting = owned_ = false;
    }
    state_.changed.notify_all();
  }
private:
  LeaseExecution& state_;
  bool owned_ = false;
  bool priority_ = false;
  bool motion_ = false;
};
}  // namespace

RobotClient::RobotClient(std::shared_ptr<grpc::Channel> channel, std::string client_id,
                         std::string lease_id, int move_timeout_ms, int io_timeout_ms,
                         std::string robot_id)
    : stub_(p::RobotControlService::NewStub(channel)),
      execution_(SharedExecution(channel, robot_id, lease_id)), client_id_(std::move(client_id)),
      lease_id_(std::move(lease_id)),
      robot_id_(std::move(robot_id)), move_timeout_ms_(move_timeout_ms),
      io_timeout_ms_(io_timeout_ms)
{}

Deadline RobotClient::CallDeadline(int timeout_ms) const
{
  return std::min(options_.deadline, Clock::now() + Milliseconds(timeout_ms));
}

template <typename Request, typename Reply>
StatusOr<Reply> RobotClient::Call(Method<Request, Reply> method,
                                  const Request& request, Deadline deadline,
                                  bool* attempted)
{
  if (attempted) *attempted = false;
  if (options_.cancelled && options_.cancelled())
    return Status::Error(StatusCode::kCancelled, "robot call cancelled");
  const auto remaining = deadline - Clock::now();
  if (remaining <= Clock::duration::zero())
    return Status::Error(StatusCode::kDeadlineExceeded, "robot call timed out");

  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + remaining);
  Reply reply;
  std::mutex mutex;
  std::condition_variable wake;
  bool done = false;
  std::thread monitor;
  if (options_.cancelled) {
    monitor = std::thread([&] {
      std::unique_lock<std::mutex> lock(mutex);
      while (!done) {
        if (options_.cancelled()) {
          context.TryCancel();
          return;
        }
        wake.wait_for(lock, Milliseconds(5));
      }
    });
  }

  Status status;
  try {
    if (attempted) *attempted = true;
    status = RpcStatus((stub_.get()->*method)(&context, request, &reply));
  } catch (const std::exception& error) {
    status = Status::Error(StatusCode::kInternal, error.what());
  } catch (...) {
    status = Status::Error(StatusCode::kInternal, "robot RPC threw");
  }
  if (monitor.joinable()) {
    {
      std::lock_guard<std::mutex> lock(mutex);
      done = true;
    }
    wake.notify_one();
    monitor.join();
  }
  if (!status.IsOk())
    return status;
  return reply;
}

template <typename Request>
StatusOr<p::CommandAccepted> RobotClient::Submit(Method<Request, p::CommandAccepted> method,
                                                 Request& request, Deadline deadline,
                                                 bool* attempted)
{
  if (attempted) *attempted = false;
  const auto remaining = std::chrono::ceil<Milliseconds>(deadline - Clock::now());
  if (remaining <= Milliseconds::zero())
    return Status::Error(StatusCode::kDeadlineExceeded, "command budget exhausted");

  p::CommandContext* context;
  if constexpr (std::is_same_v<Request, p::CommandContext>)
    context = &request;
  else
    context = request.mutable_context();
  context->set_robot_id(robot_id_);
  context->set_client_id(client_id_);
  context->set_lease_id(lease_id_);
  context->set_idempotency_key(CommandKey());
  context->set_timeout_ms(remaining.count());
  return Call(method, request, deadline, attempted);
}

StatusOr<p::Command> RobotClient::GetCommand(std::uint64_t id, Deadline deadline)
{
  p::GetCommandRequest query;
  query.set_robot_id(robot_id_);
  query.set_command_id(id);
  return Call(&Stub::GetCommand, query, deadline);
}

template <typename Request>
Status RobotClient::Execute(Method<Request, p::CommandAccepted> method, Request request,
                            Deadline deadline, CommandKind command_kind,
                            std::optional<std::uint64_t> program_generation)
{
  const bool resets_pause = command_kind == CommandKind::kStopOrRelease;
  Admission::Kind kind = Admission::kWrite;
  if (command_kind == CommandKind::kMotion)
    kind = Admission::kMotion;
  if (resets_pause)
    kind = closing_ ? Admission::kCleanup : Admission::kStopOrRelease;
  Admission admission(*execution_);
  auto status = admission.Enter(kind, options_.cancelled, deadline);
  if (!status.IsOk())
    return status;
  if (program_generation && *program_generation != execution_->stop_generation)
    return Status::Error(StatusCode::kCancelled, "program interrupted by stop");
  // A stop may have reached the controller even if its reply is lost.
  if (resets_pause)
    ++execution_->stop_generation;
  if (command_kind == CommandKind::kMotion) {
    execution_->last_motion = 0;
    execution_->unknown_motion = false;
  }
  bool attempted = false;
  auto accepted = Submit(method, request, deadline, &attempted);
  if (!accepted.ok()) {
    status = accepted.status();
    if (command_kind == CommandKind::kMotion && attempted &&
        (status.Code() == StatusCode::kCancelled ||
         status.Code() == StatusCode::kDeadlineExceeded ||
         status.Code() == StatusCode::kUnavailable ||
         status.Code() == StatusCode::kUnknownOutcome ||
         status.Code() == StatusCode::kInternal)) {
      // Retrying a cancelled submission to recover its ID could start a move
      // that the server never received. Without an ID, only releasing this
      // lease can rule out a late or still queued original request.
      execution_->unknown_motion = true;
      admission.Release();
      const auto cleanup = StopInterruptedMotion();
      if (!cleanup.IsOk())
        return Status::Error(StatusCode::kRecoveryRequired,
          status.Message() + "; motion stop failed: " + cleanup.Message());
    }
    return status;
  }
  if (command_kind == CommandKind::kMotion)
    execution_->last_motion = accepted->command_id();
  if (!resets_pause)
    admission.Release();
  status = WaitForCommand(accepted->command_id(), deadline);
  if (command_kind == CommandKind::kMotion && status.IsOk()) {
    auto completed = accepted->command_id();
    execution_->last_motion.compare_exchange_strong(completed, 0);
  }
  if (command_kind == CommandKind::kMotion && !status.IsOk()) {
    // Keep this motion's ownership until cleanup completes. Other motion
    // nodes cannot slip in between observing cancellation and sending Stop.
    const auto cleanup = StopInterruptedMotion();
    if (!cleanup.IsOk())
      return Status::Error(StatusCode::kRecoveryRequired,
        status.Message() + "; motion stop failed: " + cleanup.Message());
  }
  if (resets_pause && status.IsOk()) {
    admission.SetPaused(false);
  }
  return status;
}

Status RobotClient::StopInterruptedMotion()
{
  // A cancelled or expired operation still needs a fresh control RPC budget.
  struct RestoreOptions
  {
    CallOptions& current;
    CallOptions saved;
    ~RestoreOptions() { current = std::move(saved); }
  } restore{options_, std::move(options_)};
  options_ = {};
  const auto deadline = Clock::now() + Milliseconds(io_timeout_ms_);
  Admission cleanup(*execution_);
  auto status = cleanup.Enter(Admission::kStopOrRelease, {}, deadline);
  if (status.IsOk() && (execution_->last_motion || execution_->unknown_motion))
    status = StopAndConfirmMotion(p::STOP_MODE_CONTROLLED, deadline);
  if (!status.IsOk()) SetRecoveryRequired(true);
  return status;
}

void RobotClient::SetRecoveryRequired(bool required)
{
  {
    std::lock_guard<std::mutex> lock(execution_->mutex);
    execution_->recovery_required = required;
  }
  execution_->changed.notify_all();
}

Status RobotClient::StopAndConfirmMotion(p::StopMode mode, Deadline deadline)
{
  // Caller owns command admission throughout. A successful Stop can overtake
  // a queued move on the server; confirm that move's terminal state as well.
  bool terminal_confirmed = false;
  for (;;) {
    ++execution_->stop_generation;
    p::StopRequest request;
    request.set_mode(mode);
    auto accepted = Submit(&Stub::Stop, request, deadline);
    if (!accepted.ok()) return accepted.status();
    auto status = WaitForCommand(accepted->command_id(), deadline);
    if (!status.IsOk()) return status;
    {
      std::lock_guard<std::mutex> lock(execution_->mutex);
      execution_->paused = false;
    }
    if (execution_->unknown_motion)
      return Status::Error(StatusCode::kRecoveryRequired,
        "motion submission outcome is unknown; close and reopen the robot session");
    const auto motion_id = execution_->last_motion.load();
    if (motion_id && !terminal_confirmed) {
      auto motion = GetCommand(motion_id, deadline);
      if (!motion.ok()) return motion.status();
      switch (motion->state()) {
        case p::COMMAND_STATE_QUEUED:
        case p::COMMAND_STATE_RUNNING:
          std::this_thread::sleep_until(std::min(deadline, Clock::now() + Milliseconds(5)));
          continue;
        case p::COMMAND_STATE_SUCCEEDED:
        case p::COMMAND_STATE_TIMED_OUT:
        case p::COMMAND_STATE_CANCELLED:
        case p::COMMAND_STATE_STOPPED:
        case p::COMMAND_STATE_FAILED:
          // A queued motion might have started after the preceding Stop and
          // become terminal before this query. Stop once after observing its
          // terminal state, including failures that queue an internal stop.
          terminal_confirmed = true;
          continue;
        default:
          return Status::Error(StatusCode::kUnknownOutcome,
                               "unrecognized motion state during stop recovery");
      }
    }
    execution_->last_motion = 0;
    SetRecoveryRequired(false);
    return Status::Ok();
  }
}

Status RobotClient::WaitForCommand(std::uint64_t id, Deadline deadline, bool transition)
{
  for (;;) {
    if (transition) {
      auto status = execution_->CheckTransition();
      if (!status.IsOk())
        return status;
    }
    auto command = GetCommand(id, deadline);
    if (!command.ok())
      return command.status();
    switch (command->state()) {
      case p::COMMAND_STATE_QUEUED:
      case p::COMMAND_STATE_RUNNING:
        if (command->has_result())
          return Status::Error(StatusCode::kUnknownOutcome, "unfinished robot command has a result");
        std::this_thread::sleep_until(std::min(deadline, Clock::now() + Milliseconds(5)));
        continue;
      case p::COMMAND_STATE_SUCCEEDED:
      case p::COMMAND_STATE_TIMED_OUT:
      case p::COMMAND_STATE_CANCELLED:
      case p::COMMAND_STATE_STOPPED:
      case p::COMMAND_STATE_FAILED:
        break;
      default:
        return Status::Error(StatusCode::kUnknownOutcome, "unrecognized robot command state");
    }
    if (!command->has_result())
      return Status::Error(StatusCode::kUnknownOutcome, "terminal robot command is missing its result");
    const auto& result = command->result();
    const bool succeeded = command->state() == p::COMMAND_STATE_SUCCEEDED;
    if (succeeded != (result.code() == grpc::StatusCode::OK))
      return Status::Error(StatusCode::kUnknownOutcome, "robot command state and result disagree");
    if (succeeded)
      return Status::Ok();
    const auto& message = result.message().empty() ? p::CommandState_Name(command->state())
                                                  : result.message();
    return Status::Error(RpcStatusCode(result.code()), message, result.vendor_code());
  }
}

Status RobotClient::MoveJ(p::MoveJRequest request)
{
  return Execute(&Stub::MoveJ, std::move(request), CallDeadline(move_timeout_ms_),
                 CommandKind::kMotion);
}

Status RobotClient::MoveL(p::MoveLRequest request)
{
  return Execute(&Stub::MoveL, std::move(request), CallDeadline(move_timeout_ms_),
                 CommandKind::kMotion);
}

Status RobotClient::MoveC(p::MoveCRequest request)
{
  return Execute(&Stub::MoveC, std::move(request), CallDeadline(move_timeout_ms_),
                 CommandKind::kMotion);
}

Status RobotClient::AcquireControl()
{
  return AcquireControl(CallDeadline(io_timeout_ms_));
}

Status RobotClient::AcquireControl(Deadline deadline)
{
  return Execute(&Stub::AcquireApiControl, {}, std::min(deadline, options_.deadline));
}

Status RobotClient::ReleaseControl()
{
  return ReleaseControl(CallDeadline(io_timeout_ms_));
}

Status RobotClient::ReleaseControl(Deadline deadline)
{
  return Execute(&Stub::ReleaseApiControl, {}, std::min(deadline, options_.deadline),
                 CommandKind::kStopOrRelease);
}

Status RobotClient::PowerOn()
{
  return PowerOn(CallDeadline(io_timeout_ms_));
}

Status RobotClient::PowerOn(Deadline deadline)
{
  return Execute(&Stub::PowerOn, {}, std::min(deadline, options_.deadline));
}

void RobotClient::CloseExecution()
{
  {
    std::lock_guard<std::mutex> lock(execution_->mutex);
    execution_->closed = true;
    closing_ = true;
  }
  execution_->changed.notify_all();
}

void RobotClient::InvalidateExecution()
{
  {
    std::lock_guard<std::mutex> lock(execution_->mutex);
    execution_->closed = execution_->lost = true;
  }
  execution_->changed.notify_all();
}

Status RobotClient::SetPaused(bool pause, bool session)
{
  const auto deadline = CallDeadline(io_timeout_ms_);
  Admission admission(*execution_);
  auto status = admission.Enter(Admission::kPauseOrResume, options_.cancelled, deadline);
  if (!status.IsOk())
    return status;
  if (!pause) {
    std::lock_guard<std::mutex> lock(execution_->mutex);
    if (execution_->recovery_required)
      return Status::Error(StatusCode::kRecoveryRequired,
                           "robot motion requires confirmed stop or session recovery");
    if (!session && execution_->session_paused)
      return Status::Error(StatusCode::kFailedPrecondition,
                           "robot session is paused by its node lifecycle");
  }
  for (;;) {
    status = execution_->CheckTransition();
    if (!status.IsOk())
      return status;
    auto state = ReadState(deadline);
    if (!state.ok())
      return state.status();
    if (!state->connected() || !state->api_control())
      return Status::Error(StatusCode::kFailedPrecondition, "robot is not under API control");
    if (!pause && (!state->servo_on() || state->emergency_stop() || state->alarm_active()))
      return Status::Error(StatusCode::kFailedPrecondition, "robot cannot resume");

    const bool moving = state->moving() || state->program_running();
    const auto motion_id = execution_->last_motion.load();
    if (pause && !state->paused() && !moving && motion_id) {
      // The controller may already have accepted a move that GetState has not
      // sampled yet. Hold it when it starts, or hold locally if it finishes.
      auto motion = GetCommand(motion_id, deadline);
      if (!motion.ok() && motion.status().Code() != StatusCode::kNotFound)
        return motion.status();
      if (motion.ok() && (motion->state() == p::COMMAND_STATE_QUEUED ||
                          motion->state() == p::COMMAND_STATE_RUNNING)) {
        std::this_thread::sleep_until(std::min(deadline, Clock::now() + Milliseconds(5)));
        continue;
      }
      // Keep the accepted ID until a confirmed stop or the next motion. A
      // failed command can be terminal before its internal Stop has run.
    }
    if ((pause && !state->paused() && moving) || (!pause && state->paused())) {
      p::CommandContext request;
      status = execution_->CheckTransition();
      if (!status.IsOk())
        return status;
      auto accepted = Submit(pause ? &Stub::Hold : &Stub::Resume, request, deadline);
      if (!accepted.ok()) {
        // Controller motion can finish between the state query and dispatch.
        if (accepted.status().Code() != StatusCode::kFailedPrecondition)
          return accepted.status();
        std::this_thread::sleep_until(std::min(deadline, Clock::now() + Milliseconds(5)));
        continue;
      }
      status = WaitForCommand(accepted->command_id(), deadline, true);
      if (!status.IsOk())
        return status;
      // The driver has changed state. Observe its next published snapshot
      // before an immediately following Hold/Resume can see stale flags.
      if (pause)
        admission.SetPaused(true);
      for (;;) {
        status = execution_->CheckTransition();
        if (!status.IsOk())
          return status;
        auto observed = ReadState(deadline);
        if (!observed.ok())
          return observed.status();
        if (observed->paused() == pause ||
            (pause && !observed->moving() && !observed->program_running()))
          break;
        std::this_thread::sleep_until(std::min(deadline, Clock::now() + Milliseconds(5)));
      }
    }
    admission.SetPaused(pause);
    status = execution_->CheckTransition();
    if (status.IsOk() && session) {
      std::lock_guard<std::mutex> lock(execution_->mutex);
      execution_->session_paused = pause;
    }
    return status;
  }
}

Status RobotClient::Hold() { return SetPaused(true); }
Status RobotClient::Resume() { return SetPaused(false); }
Status RobotClient::SetSessionPaused(bool pause) { return SetPaused(pause, true); }

Status RobotClient::ClearFault()
{
  return Execute(&Stub::ClearFault, {}, CallDeadline(io_timeout_ms_));
}

Status RobotClient::Stop(unsigned mode)
{
  p::StopMode wire_mode;
  switch (mode) {
    case 0: wire_mode = p::STOP_MODE_CONTROLLED; break;
    case 1: wire_mode = p::STOP_MODE_QUICK; break;
    case 2: wire_mode = p::STOP_MODE_POWER_OFF_REQUEST; break;
    default: return Status::Error(StatusCode::kInvalidArgument, "invalid stop mode");
  }
  const auto deadline = CallDeadline(io_timeout_ms_);
  Admission admission(*execution_);
  auto status = admission.Enter(closing_ ? Admission::kCleanup : Admission::kStopOrRelease,
                                 options_.cancelled, deadline);
  if (!status.IsOk()) return status;
  status = StopAndConfirmMotion(wire_mode, deadline);
  if (!status.IsOk()) SetRecoveryRequired(true);
  return status;
}

Status RobotClient::SetSpeed(unsigned ratio)
{
  p::SetSpeedRequest request;
  request.set_ratio(ratio);
  return Execute(&Stub::SetSpeed, std::move(request), CallDeadline(io_timeout_ms_));
}

Status RobotClient::RunProgram(const std::string& name)
{
  // Each lease has one selected program. A second node cannot replace the
  // selection between the first node's LoadProgram and StartProgram.
  if (execution_->running_program.exchange(true))
    return Status::Error(StatusCode::kFailedPrecondition, "another program is active");
  struct Reset
  {
    std::atomic<bool>& running;
    ~Reset() { running = false; }
  } reset{execution_->running_program};
  const auto generation = execution_->stop_generation.load();
  const auto deadline = CallDeadline(move_timeout_ms_);
  p::LoadProgramRequest load;
  load.set_name(name);
  auto status = Execute(&Stub::LoadProgram, std::move(load), deadline,
                        CommandKind::kWrite, generation);
  if (!status.IsOk())
    return status;
  return Execute(&Stub::StartProgram, {}, deadline, CommandKind::kMotion, generation);
}

Status RobotClient::Jog(p::JogRequest request)
{
  return Execute(&Stub::Jog, std::move(request), CallDeadline(io_timeout_ms_));
}

Status RobotClient::WriteDO(unsigned index, bool value)
{
  p::WriteDORequest request;
  request.set_index(index);
  request.set_value(value);
  return Execute(&Stub::WriteDO, std::move(request), CallDeadline(io_timeout_ms_));
}

StatusOr<bool> RobotClient::ReadIo(unsigned index,
                                   Method<p::ReadDigitalIoRequest, p::DigitalIoValue> method)
{
  p::ReadDigitalIoRequest request;
  request.set_robot_id(robot_id_);
  request.set_index(index);
  auto reply = Call(method, request, CallDeadline(io_timeout_ms_));
  if (!reply.ok())
    return reply.status();
  return reply->value();
}

StatusOr<bool> RobotClient::ReadDI(unsigned index)
{
  return ReadIo(index, &Stub::ReadDigitalInput);
}

StatusOr<bool> RobotClient::ReadDO(unsigned index)
{
  return ReadIo(index, &Stub::ReadDigitalOutput);
}

StatusOr<p::RobotState> RobotClient::ReadState(Deadline deadline)
{
  p::GetStateRequest request;
  request.set_robot_id(robot_id_);
  return Call(&Stub::GetState, request, deadline);
}

StatusOr<p::RobotState> RobotClient::ReadState()
{
  return ReadState(CallDeadline(io_timeout_ms_));
}

StatusOr<p::AlarmList> RobotClient::ReadAlarms()
{
  p::GetStateRequest request;
  request.set_robot_id(robot_id_);
  // EFORT may need to download the controller log to resolve alarm details.
  return Call(&Stub::ReadAlarms, request,
              CallDeadline(std::max(move_timeout_ms_, io_timeout_ms_)));
}
}  // namespace robot_client
