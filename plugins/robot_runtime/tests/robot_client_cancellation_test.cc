#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>

#include <grpcpp/grpcpp.h>

#include "robot_client/robot_client.h"
#include "robot_client/robot_session.h"

namespace {
namespace api = robot::v1;
using ClientCode = robot_client::StatusCode;
using namespace std::chrono_literals;

void Require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error(message);
}

void Check(const robot_client::Status& status) {
  Require(status.IsOk(), status.Message());
}

// Stop affects executing motion. A previously accepted queued motion can
// still start later, matching the command queue behavior relevant to cleanup.
class ControlledRobot final : public api::RobotControlService::Service {
 public:
  explicit ControlledRobot(api::CommandState initial_state,
                           bool uncertain_submission = false)
      : motion_state_(initial_state), uncertain_submission_(uncertain_submission) {}

  grpc::Status AcquireApiControl(grpc::ServerContext*, const api::CommandContext* request,
                                 api::CommandAccepted* reply) override {
    acquire_budget_ms = request->timeout_ms();
    reply->set_command_id(3001);
    return grpc::Status::OK;
  }

  grpc::Status PowerOn(grpc::ServerContext*, const api::CommandContext* request,
                       api::CommandAccepted* reply) override {
    power_budget_ms = request->timeout_ms();
    reply->set_command_id(3002);
    return grpc::Status::OK;
  }

  grpc::Status AcquireControlLease(grpc::ServerContext*, const api::AcquireControlLeaseRequest*,
                                   api::ControlLease* reply) override {
    reply->set_lease_id("lease");
    reply->set_expires_in_ms(3000);
    return grpc::Status::OK;
  }

  grpc::Status GetState(grpc::ServerContext*, const api::GetStateRequest*,
                        api::RobotState* reply) override {
    reply->set_connected(true);
    reply->set_api_control(true);
    return grpc::Status::OK;
  }

  grpc::Status ReadAlarms(grpc::ServerContext*, const api::GetStateRequest*,
                          api::AlarmList* reply) override {
    if (reject_alarm_read)
      return grpc::Status(grpc::StatusCode::UNAVAILABLE, "alarm download failed");
    std::this_thread::sleep_for(200ms);
    auto* alarm = reply->add_alarms();
    alarm->set_code(37);
    alarm->set_severity(2);
    alarm->set_occurred_at("12:34:56");
    alarm->set_message("fixture alarm");
    return grpc::Status::OK;
  }

  grpc::Status ReadDigitalInput(grpc::ServerContext*, const api::ReadDigitalIoRequest*,
                                api::DigitalIoValue*) override {
    std::this_thread::sleep_for(200ms);
    return grpc::Status::OK;
  }

  std::atomic<bool> reject_alarm_read{false};

  grpc::Status ReleaseApiControl(grpc::ServerContext*, const api::CommandContext* request,
                                 api::CommandAccepted* reply) override {
    std::lock_guard<std::mutex> lock(mutex_);
    release_budget_ms = request->timeout_ms();
    if (reject_cleanup)
      return grpc::Status(grpc::StatusCode::UNAVAILABLE, "control release unavailable");
    release_ready_ = std::chrono::steady_clock::now() + release_delay;
    reply->set_command_id(3003);
    return grpc::Status::OK;
  }

  grpc::Status ReleaseControlLease(grpc::ServerContext*, const api::ReleaseControlLeaseRequest*,
                                   google::protobuf::Empty*) override {
    ++lease_releases;
    if (reject_cleanup)
      return grpc::Status(grpc::StatusCode::UNAVAILABLE, "lease release unavailable");
    return grpc::Status::OK;
  }

  std::atomic<std::int64_t> acquire_budget_ms{0};
  std::atomic<std::int64_t> power_budget_ms{0};
  std::atomic<std::int64_t> release_budget_ms{0};
  std::atomic<unsigned> lease_releases{0};
  bool reject_power = false;
  bool reject_cleanup = false;
  std::chrono::milliseconds release_delay{0};

  grpc::Status MoveL(grpc::ServerContext*, const api::MoveLRequest* request,
                     api::CommandAccepted* reply) override {
    std::lock_guard<std::mutex> lock(mutex_);
    ++move_calls_;
    const auto& key = request->context().idempotency_key();
    const auto found = moves_.find(key);
    if (found != moves_.end()) {
      reply->set_command_id(found->second);
      return grpc::Status::OK;
    }
    const auto id = moves_.size() + 1;
    moves_.emplace(key, id);
    if (id > 1 && !terminal_observed_)
      motion_entered_before_cleanup_ = true;
    reply->set_command_id(id);
    changed_.notify_all();
    if (id == 1 && uncertain_submission_)
      return grpc::Status(grpc::StatusCode::UNAVAILABLE,
                          "the accepted motion reply was lost");
    return grpc::Status::OK;
  }

  grpc::Status Stop(grpc::ServerContext*, const api::StopRequest*,
                    api::CommandAccepted* reply) override {
    std::lock_guard<std::mutex> lock(mutex_);
    ++stop_calls_;
    if (fail_stop_)
      return grpc::Status(grpc::StatusCode::UNAVAILABLE, "stop transport failed");
    if (motion_state_ == api::COMMAND_STATE_RUNNING)
      motion_state_ = api::COMMAND_STATE_STOPPED;
    reply->set_command_id(1000 + stop_calls_);
    changed_.notify_all();
    return grpc::Status::OK;
  }

  grpc::Status GetCommand(grpc::ServerContext*, const api::GetCommandRequest* request,
                          api::Command* reply) override {
    std::lock_guard<std::mutex> lock(mutex_);
    reply->set_command_id(request->command_id());
    if (request->command_id() == 3002 && reject_power) {
      reply->set_state(api::COMMAND_STATE_FAILED);
      reply->mutable_result()->set_code(grpc::StatusCode::FAILED_PRECONDITION);
      reply->mutable_result()->set_vendor_code(16);
      reply->mutable_result()->set_message("PowerOn: setting controller parameter failed");
      return grpc::Status::OK;
    }
    if (request->command_id() == 3003 && std::chrono::steady_clock::now() < release_ready_) {
      reply->set_state(api::COMMAND_STATE_RUNNING);
      return grpc::Status::OK;
    }
    const auto state = request->command_id() == 1
                         ? motion_state_ : api::COMMAND_STATE_SUCCEEDED;
    reply->set_state(state);
    if (request->command_id() == 1) {
      ++first_motion_queries_;
      terminal_observed_ = state == api::COMMAND_STATE_STOPPED;
      changed_.notify_all();
    }
    if (state == api::COMMAND_STATE_STOPPED) {
      reply->mutable_result()->set_code(grpc::StatusCode::CANCELLED);
      reply->mutable_result()->set_message("motion stopped");
    } else if (state == api::COMMAND_STATE_SUCCEEDED) {
      reply->mutable_result()->set_code(grpc::StatusCode::OK);
    }
    return grpc::Status::OK;
  }

  grpc::Status WriteDO(grpc::ServerContext*, const api::WriteDORequest*,
                       api::CommandAccepted* reply) override {
    std::lock_guard<std::mutex> lock(mutex_);
    ++write_calls_;
    reply->set_command_id(2000 + write_calls_);
    return grpc::Status::OK;
  }

  void WaitForMotionQuery() {
    std::unique_lock<std::mutex> lock(mutex_);
    Require(changed_.wait_for(lock, 2s, [&] { return first_motion_queries_ > 0; }),
            "the client did not observe its accepted motion");
  }

  void StartQueuedMotion() {
    std::lock_guard<std::mutex> lock(mutex_);
    Require(motion_state_ == api::COMMAND_STATE_QUEUED,
            "the controlled motion was no longer queued");
    motion_state_ = api::COMMAND_STATE_RUNNING;
  }

  void FailStop(bool fail) {
    std::lock_guard<std::mutex> lock(mutex_);
    fail_stop_ = fail;
  }

  unsigned MoveCalls() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return move_calls_;
  }

  unsigned StopCalls() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stop_calls_;
  }

  unsigned WriteCalls() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return write_calls_;
  }

  bool MotionEnteredBeforeCleanup() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return motion_entered_before_cleanup_;
  }

 private:
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  std::chrono::steady_clock::time_point release_ready_;
  std::map<std::string, std::uint64_t> moves_;
  api::CommandState motion_state_;
  const bool uncertain_submission_;
  bool fail_stop_ = false;
  bool terminal_observed_ = false;
  bool motion_entered_before_cleanup_ = false;
  unsigned first_motion_queries_ = 0;
  unsigned move_calls_ = 0;
  unsigned stop_calls_ = 0;
  unsigned write_calls_ = 0;
};

class Fixture {
 public:
  explicit Fixture(api::CommandState initial_state, bool uncertain_submission = false)
      : robot(initial_state, uncertain_submission) {
    grpc::ServerBuilder builder;
    int port = 0;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
    builder.RegisterService(&robot);
    server_ = builder.BuildAndStart();
    Require(server_ && port != 0, "failed to start the controlled gRPC server");
    endpoint = "127.0.0.1:" + std::to_string(port);
    channel_ = grpc::CreateChannel(endpoint, grpc::InsecureChannelCredentials());
  }

  ~Fixture() { server_->Shutdown(); }

  std::unique_ptr<robot_client::RobotClient> Client(int move_timeout_ms = 3000,
                                                    int io_timeout_ms = 1000) {
    return std::make_unique<robot_client::RobotClient>(
        channel_, "cancel-test", "lease", move_timeout_ms, io_timeout_ms, "robot");
  }

  ControlledRobot robot;
  std::string endpoint;

 private:
  std::unique_ptr<grpc::Server> server_;
  std::shared_ptr<grpc::Channel> channel_;
};

api::MoveLRequest Motion() {
  api::MoveLRequest request;
  request.mutable_target()->mutable_pose()->set_x_mm(1.0);
  request.mutable_profile()->set_speed_mm_per_second(10);
  return request;
}

void ControlAndPowerUseCallerDeadline() {
  Fixture fixture(api::COMMAND_STATE_SUCCEEDED);
  auto client = fixture.Client();
  Check(client->AcquireControl());
  Check(client->PowerOn());
  Check(client->ReleaseControl());
  Require(fixture.robot.acquire_budget_ms > 0 && fixture.robot.acquire_budget_ms <= 1000 &&
              fixture.robot.power_budget_ms > 0 && fixture.robot.power_budget_ms <= 1000 &&
              fixture.robot.release_budget_ms > 0 && fixture.robot.release_budget_ms <= 1000,
          "ordinary control, power and release commands must retain the I/O timeout");

  const auto deadline = std::chrono::steady_clock::now() + 5s;
  Check(client->AcquireControl(deadline));
  Check(client->PowerOn(deadline));
  const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(
      deadline - std::chrono::steady_clock::now()).count();
  Require(fixture.robot.acquire_budget_ms <= 5000 && fixture.robot.power_budget_ms >= remaining &&
              fixture.robot.power_budget_ms <= fixture.robot.acquire_budget_ms,
          "control and power must submit the remaining shared startup budget");
}

void FailedOpenCleansUpControl(bool reject_cleanup) {
  Fixture fixture(api::COMMAND_STATE_SUCCEEDED);
  fixture.robot.reject_power = true;
  fixture.robot.reject_cleanup = reject_cleanup;
  fixture.robot.release_delay = 250ms;
  robot_client::RobotSessionConfig config;
  config.endpoint = fixture.endpoint;
  config.robot_id = "robot";
  config.move_timeout_ms = 2000;
  config.io_timeout_ms = 100;
  robot_client::RobotSession session(config);
  const auto failure = session.Open();
  std::string expected = "PowerOn: setting controller parameter failed";
  if (reject_cleanup)
    expected += "; cleanup: ReleaseApiControl: control release unavailable"
                "; cleanup: ReleaseControlLease: lease release unavailable";
  Require(failure.Code() == ClientCode::kFailedPrecondition && failure.VendorCode() == 16 &&
              failure.Message() == expected,
          "failed open lost the power-on error or misreported cleanup: " + failure.Message());
  Require(fixture.robot.release_budget_ms > config.io_timeout_ms &&
              fixture.robot.release_budget_ms <= config.move_timeout_ms &&
              fixture.robot.lease_releases == 1,
          "failed open must submit control release with a bounded cleanup budget, then return its lease");
}

void AlarmDownloadDeadline() {
  Fixture fixture(api::COMMAND_STATE_SUCCEEDED);
  auto client = fixture.Client(2000, 50);
  const auto alarms = client->ReadAlarms();
  Require(alarms.ok() && alarms->alarms_size() == 1, "delayed alarm list was lost");
  const auto& alarm = alarms->alarms(0);
  Require(alarm.code() == 37 && alarm.severity() == 2 && alarm.occurred_at() == "12:34:56" &&
              alarm.message() == "fixture alarm", "alarm details were lost");
  Require(fixture.Client(50, 2000)->ReadAlarms().ok(), "longer I/O timeout was shortened");
  Require(fixture.Client(50, 60)->ReadAlarms().status().Code() == ClientCode::kDeadlineExceeded,
          "alarm download exceeded both configured timeouts");
  Require(client->ReadDI(1).status().Code() == ClientCode::kDeadlineExceeded,
          "alarm download budget leaked into ordinary I/O");
  client->SetDeadline(std::chrono::steady_clock::now() + 50ms);
  Require(client->ReadAlarms().status().Code() == ClientCode::kDeadlineExceeded,
          "alarm download ignored caller deadline");
  client->SetDeadline(robot_client::Deadline::max());
  fixture.robot.reject_alarm_read = true;
  const auto rejected = client->ReadAlarms();
  Require(rejected.status().Code() == ClientCode::kUnavailable &&
              rejected.status().Message() == "alarm download failed", "alarm RPC error was lost");
  client->SetCancellation([] { return true; });
  Require(client->ReadAlarms().status().Code() == ClientCode::kCancelled,
          "cancelled alarm download still ran");
}

void QueuedCancellationBlocksNextMotion() {
  Fixture fixture(api::COMMAND_STATE_QUEUED);
  auto first = fixture.Client();
  auto next = fixture.Client();
  std::atomic<bool> cancelled{false};
  first->SetCancellation([&] { return cancelled.load(); });
  auto interrupted = std::async(std::launch::async, [&] { return first->MoveL(Motion()); });
  fixture.robot.WaitForMotionQuery();
  cancelled.store(true);
  auto following = std::async(std::launch::async, [&] { return next->MoveL(Motion()); });
  Require(interrupted.wait_for(60ms) == std::future_status::timeout,
          "cleanup returned while the accepted motion was still queued");
  Require(following.wait_for(60ms) == std::future_status::timeout &&
              fixture.robot.MoveCalls() == 1,
          "another motion was submitted during cancellation cleanup");
  fixture.robot.StartQueuedMotion();
  const auto result = interrupted.get();
  Require(result.Code() == ClientCode::kCancelled,
          "queued cancellation did not finish with cancellation: " + result.Message());
  Check(following.get());
  Require(!fixture.robot.MotionEnteredBeforeCleanup(),
          "a new motion started before the interrupted motion was confirmed terminal");
}

void FailedCleanupBlocksWritesUntilRecovered() {
  Fixture fixture(api::COMMAND_STATE_RUNNING);
  fixture.robot.FailStop(true);
  auto first = fixture.Client();
  auto next = fixture.Client();
  std::atomic<bool> cancelled{false};
  first->SetCancellation([&] { return cancelled.load(); });
  auto interrupted = std::async(std::launch::async, [&] { return first->MoveL(Motion()); });
  fixture.robot.WaitForMotionQuery();
  cancelled.store(true);
  Require(interrupted.get().Code() == ClientCode::kRecoveryRequired,
          "a failed cancellation stop did not require recovery");
  Require(next->MoveL(Motion()).Code() == ClientCode::kRecoveryRequired &&
              fixture.robot.MoveCalls() == 1,
          "a new motion escaped the failed-cleanup block");
  Require(next->WriteDO(7, true).Code() == ClientCode::kRecoveryRequired &&
              fixture.robot.WriteCalls() == 0,
          "a write escaped the failed-cleanup block");
  fixture.robot.FailStop(false);
  Check(next->Stop(0));
  Check(next->MoveL(Motion()));
  Require(!fixture.robot.MotionEnteredBeforeCleanup(),
          "explicit stop cleared recovery before the interrupted command became terminal");
}

void UncertainSubmissionIsNotReplayed() {
  Fixture fixture(api::COMMAND_STATE_RUNNING, true);
  auto first = fixture.Client();
  auto next = fixture.Client();
  Require(first->MoveL(Motion()).Code() == ClientCode::kRecoveryRequired,
          "a lost acceptance reply did not require recovery");
  Require(fixture.robot.MoveCalls() == 1 && fixture.robot.StopCalls() > 0,
          "uncertain submission was replayed or skipped its stop attempt");
  Require(next->MoveL(Motion()).Code() == ClientCode::kRecoveryRequired &&
              fixture.robot.MoveCalls() == 1,
          "uncertain motion allowed another motion to be submitted");
  Require(next->Stop(0).Code() == ClientCode::kRecoveryRequired,
          "stop cleared recovery for an unidentified motion");
  Require(next->MoveL(Motion()).Code() == ClientCode::kRecoveryRequired &&
              fixture.robot.MoveCalls() == 1,
          "a motion was dispatched after unresolved submission recovery");
}
}  // namespace

int main() {
  try {
    ControlAndPowerUseCallerDeadline();
    FailedOpenCleansUpControl(false);
    FailedOpenCleansUpControl(true);
    AlarmDownloadDeadline();
    QueuedCancellationBlocksNextMotion();
    FailedCleanupBlocksWritesUntilRecovered();
    UncertainSubmissionIsNotReplayed();
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
