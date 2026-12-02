#include <atomic>
#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#include "EfortSdk.h"
#include "efort_driver.h"
#include "robot/control/command_executor.h"

// 测试替身拦截所用的 SDK 调用并模拟状态变化，同时链接真实 SDK 核对 ABI。
namespace {

constexpr unsigned int kDeviceId = 42;
bool connected = false;
bool api_enabled = true;
bool last_wait_flag = false;
std::atomic<bool> moving{false};
std::atomic<bool> sdk_point_moving{false};
std::atomic<double> joint_angle{0.0};
std::atomic<unsigned int> point_holds{0};
int releases = 0;
int automatic_power_ons = 0;
int automatic_power_offs = 0;
int manual_power_offs = 0;
unsigned int speed_ratio = 0;
std::atomic<bool> block_next_speed{false};
std::promise<void> speed_entered;
std::promise<void> release_speed;
std::atomic<int> jog_calls{0};
int stop_state_queries = 0;
int stopped_programs = 0;
int key_mode_result = ERROR_OK;
RoboxKeyMode key_mode = ROBOX_MODE_AUTO;
std::string started_program;
std::atomic<unsigned int> program_starts{0};
std::atomic<RoboxProgramState> program_state{RPL_INIT};

void Expect(bool condition, const char* message) {
  if (!condition) {
    std::cerr << message << '\n';
    std::exit(EXIT_FAILURE);
  }
}

void CheckDevice(unsigned int id) {
  Expect(connected && id == kDeviceId, "SDK call targeted the wrong connection");
}

}  // namespace

namespace RobotAPI {

int ConnectRobot(const std::string, unsigned int& id, bool, bool, int, bool) {
  Expect(!connected, "unexpected second connection");
  connected = true;
  id = kDeviceId;
  return ERROR_OK;
}

void DisconnectRobot(unsigned int& id) {
  CheckDevice(id);
  connected = false;
  id = 0;
}

bool IsConnected(unsigned int id) {
  CheckDevice(id);
  return true;
}

int GetCurrentRobotType(std::string& type, unsigned int id) {
  CheckDevice(id);
  type = "ER7-900";
  return ERROR_OK;
}

bool IsApiControl(unsigned int id) {
  CheckDevice(id);
  return api_enabled;
}

int EnableApiControl(bool enabled, unsigned int id) {
  CheckDevice(id);
  api_enabled = enabled;
  if (!enabled) {
    ++releases;
  }
  return ERROR_OK;
}

int GetCurrentKeyMode(RoboxKeyMode& result, unsigned int id) {
  CheckDevice(id);
  result = key_mode;
  return key_mode_result;
}

int PowerOn(unsigned int id) {
  CheckDevice(id);
  ++automatic_power_ons;
  return ERROR_OK;
}

int PowerOff(unsigned int id) {
  CheckDevice(id);
  ++automatic_power_offs;
  return ERROR_OK;
}

int PowerOffManual(unsigned int id) {
  CheckDevice(id);
  ++manual_power_offs;
  return ERROR_OK;
}

int SetGlobalSpeed(unsigned int ratio, unsigned int id) {
  CheckDevice(id);
  if (block_next_speed.exchange(false)) {
    speed_entered.set_value();
    release_speed.get_future().wait();
  }
  speed_ratio = ratio;
  return ERROR_OK;
}

int SetJogMode(int, unsigned int id) {
  CheckDevice(id);
  ++jog_calls;
  return ERROR_OK;
}

int Jog1Plus(bool, unsigned int id) {
  CheckDevice(id);
  ++jog_calls;
  return ERROR_OK;
}

int GetRobotStatusData(RunInfo& info, unsigned int id) {
  CheckDevice(id);
  info.keyMode = key_mode;
  info.velocity = speed_ratio;
  info.programStatus = program_state.load();
  return ERROR_OK;
}

int GetCurrentServoStatus(bool& value, unsigned int id) {
  CheckDevice(id);
  value = true;
  return ERROR_OK;
}

int GetCurrentEmgStatus(bool& value, unsigned int id) {
  CheckDevice(id);
  value = false;
  return ERROR_OK;
}

int GetCurrentAlarmStatus(bool& value, unsigned int id) {
  CheckDevice(id);
  value = false;
  return ERROR_OK;
}

int GetMoveState2(bool& value, unsigned int id) {
  CheckDevice(id);
  value = moving;
  return ERROR_OK;
}

int GetCurrentProStatus(RoboxProgramState& value, unsigned int id) {
  CheckDevice(id);
  ++stop_state_queries;
  value = program_state.load();
  return ERROR_OK;
}

int StopProgram(unsigned int id) {
  CheckDevice(id);
  ++stopped_programs;
  program_state = RPL_STOPPED;
  return ERROR_OK;
}

int GetMoveState(bool& value, unsigned int id) {
  CheckDevice(id);
  value = sdk_point_moving.load();
  return ERROR_OK;
}

int MOVEHOLD(unsigned int id) {
  CheckDevice(id);
  ++point_holds;
  return ERROR_OK;
}

int MOVECLEAR(unsigned int id) {
  CheckDevice(id);
  return ERROR_OK;
}

int GetJointPos(RobotJoint& joints, unsigned int id) {
  CheckDevice(id);
  for (int axis = 0; axis < ER_JOINT_NUM; ++axis) {
    joints.j[axis] = joint_angle.load();
  }
  return ERROR_OK;
}

int CheckTarget(PointJ, std::string, std::string, unsigned int id) {
  CheckDevice(id);
  return ERROR_OK;
}
int SetCurrentToolByName(std::string, unsigned int id) {
  CheckDevice(id);
  return ERROR_OK;
}
int SetCurrentUframeByName(std::string, unsigned int id) {
  CheckDevice(id);
  return ERROR_OK;
}
int MJOINT(double[], int, double, unsigned int id, int, PrintFlag) {
  CheckDevice(id);
  return ERROR_OK;
}

int GetBaseCoordinatePos2(RobotPos&, unsigned int id) {
  CheckDevice(id);
  return ERROR_OK;
}

int LoadProgram(std::string name, unsigned int id, bool wait) {
  CheckDevice(id);
  last_wait_flag = wait;
  return name == "approved.xpl" ? ERROR_OK : ERROR_THIRD_FILE_NOTEXIST;
}

int LoadWithStartPro(std::string name, unsigned int id) {
  CheckDevice(id);
  started_program = name;
  ++program_starts;
  return ERROR_OK;
}

}  // namespace RobotAPI

namespace {

template <typename Predicate>
void WaitFor(Predicate condition, const char* message) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!condition()) {
    Expect(std::chrono::steady_clock::now() < deadline, message);
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}

void CheckStopCancelsQueuedJog(const robot::ConnectionOptions& connection) {
  using namespace std::chrono_literals;
  key_mode = ROBOX_MODE_MANUAL;
  speed_ratio = 10;
  program_state = RPL_INIT;
  robot::SafetyPolicy policy;
  policy.motion_enabled = true;
  policy.joint_limits_verified = true;
  policy.joint_limits.resize(6, {-170, 170});
  robot::CommandExecutor executor(std::make_unique<robot::EfortDriver>(), policy);
  Expect(executor.Start(connection).ok(), "queued jog test startup");
  const auto lease = executor.AcquireControlLease("jog-test");
  Expect(lease.ok(), "queued jog test lease");
  robot::CommandRequest request;
  request.client_id = "jog-test";
  request.lease_id = lease.value().id;
  request.type = robot::CommandType::kAcquireControl;
  request.idempotency_key = "acquire-for-jog";
  Expect(executor.Submit(request).ok(), "queued jog test control acquisition");
  WaitFor([&] { return executor.GetState().api_control; }, "control not acquired");

  // 让工作线程停在 SDK 调用内，保证两条待比较的命令都已入队，再检查停止优先级。
  block_next_speed = true;
  request.type = robot::CommandType::kSetGlobalSpeed;
  request.payload = robot::SpeedPayload{10};
  request.idempotency_key = "hold-worker-inside-set-speed";
  Expect(executor.Submit(request).ok(), "could not queue speed change");
  Expect(speed_entered.get_future().wait_for(2s) == std::future_status::ready,
         "worker did not enter SetGlobalSpeed");
  request.type = robot::CommandType::kJog;
  request.payload = robot::JogCommand{};
  request.idempotency_key = "queued-jog";
  const auto jog = executor.Submit(request);
  Expect(jog.ok(), "could not queue jog");
  request.type = robot::CommandType::kStop;
  request.payload = robot::StopPayload{};
  request.idempotency_key = "priority-stop";
  const auto stop = executor.Submit(request);
  Expect(stop.ok(), "could not queue priority stop");
  release_speed.set_value();

  WaitFor([&] {
    return executor.GetCommand(stop.value()).value().state ==
           robot::CommandState::kSucceeded;
  }, "priority stop did not finish");
  Expect(executor.GetCommand(jog.value()).value().state ==
             robot::CommandState::kCancelled && jog_calls == 0,
         "stop must cancel the older jog before it reaches the SDK");
  executor.Shutdown();
  key_mode = ROBOX_MODE_AUTO;
}

void CheckPointResults(robot::CommandExecutor& executor, robot::CommandRequest request) {
  using namespace std::chrono_literals;
  const auto move = [&](const char* key, double target,
                        std::chrono::milliseconds timeout = 2s) {
    robot::MoveJPayload payload;
    payload.target.position.degrees.assign(6, target);
    request.type = robot::CommandType::kMoveJ;
    request.idempotency_key = key;
    request.payload = payload;
    request.timeout = timeout;
    const auto id = executor.Submit(request);
    Expect(id.ok(), key);
    return id.value();
  };
  const auto expect_state = [&](std::uint64_t id, robot::CommandState expected) {
    WaitFor([&] {
      const auto command = executor.GetCommand(id);
      return command.ok() && command.value().state == expected;
    }, "unexpected point command state");
  };

  const auto delayed = move("delayed point start", 12.0);
  WaitFor([&] { return executor.GetState().point_motion == robot::PointMotionProgress::kPending; },
          "accepted SDK move did not enter pending");
  const auto sequence = executor.GetState().sequence;
  WaitFor([&] { return executor.GetState().sequence > sequence + 6; },
          "delayed point test did not cross start grace");
  moving = true;
  WaitFor([&] { return executor.GetState().moving; }, "unrelated motion not sampled");
  moving = false;
  WaitFor([&] { return !executor.GetState().moving; }, "unrelated motion did not stop");
  expect_state(delayed, robot::CommandState::kRunning);
  sdk_point_moving = true;
  WaitFor([&] { return executor.GetState().point_motion == robot::PointMotionProgress::kMoving; },
          "SDK move did not start");
  sdk_point_moving = false;
  expect_state(delayed, robot::CommandState::kSucceeded);

  const auto short_move = move("short joint move", 13.0);
  joint_angle = 13.0;
  expect_state(short_move, robot::CommandState::kSucceeded);

  const auto holds = point_holds.load();
  const auto never_started = move("unconfirmed joint move", 14.0, 120ms);
  expect_state(never_started, robot::CommandState::kTimedOut);
  expect_state(never_started + 1, robot::CommandState::kSucceeded);
  Expect(point_holds.load() > holds, "pending SDK point was cleared without a hold");
}

void CheckProgramResults(const robot::ConnectionOptions& connection) {
  using namespace std::chrono_literals;
  robot::SafetyPolicy policy;
  policy.motion_enabled = true;
  policy.joint_limits_verified = true;
  policy.joint_limits.resize(6, {-170, 170});
  policy.program_execution_enabled = true;
  policy.approved_programs = {"approved.xpl"};
  robot::ExecutorOptions options;
  options.state_poll_interval = 5ms;
  options.motion_start_grace = 20ms;
  robot::CommandExecutor executor(std::make_unique<robot::EfortDriver>(), policy, options);
  program_state = RPL_ENDED;  // 新程序刚启动，控制器仍可能返回上一次运行的终态。
  Expect(executor.Start(connection).ok(), "program test executor startup");
  const auto lease = executor.AcquireControlLease("program-test");
  Expect(lease.ok(), "program test lease");

  robot::CommandRequest request;
  request.client_id = "program-test";
  request.lease_id = lease.value().id;
  const auto submit = [&](robot::CommandType type, const char* key) {
    request.type = type;
    request.idempotency_key = key;
    const auto result = executor.Submit(request);
    Expect(result.ok(), key);
    return result.value();
  };
  const auto wait_command = [&](std::uint64_t id, robot::CommandState expected) {
    WaitFor([&] {
      const auto command = executor.GetCommand(id);
      return command.ok() && command.value().state == expected;
    }, "unexpected program command state");
  };
  wait_command(submit(robot::CommandType::kAcquireControl, "acquire"),
               robot::CommandState::kSucceeded);
  WaitFor([&] { return executor.GetState().api_control; }, "API control was not observed");
  CheckPointResults(executor, request);
  request.payload = robot::ProgramPayload{"approved.xpl"};
  wait_command(submit(robot::CommandType::kLoadProgram, "load"),
               robot::CommandState::kSucceeded);
  request.payload = std::monostate{};
  const auto start_program = [&](const char* key) {
    const auto before = program_starts.load();
    const auto id = submit(robot::CommandType::kStartProgram, key);
    WaitFor([&] { return program_starts.load() > before; },
            "program was not dispatched to the SDK");
    return id;
  };
  const auto stopped = start_program("start-then-stop");
  const auto sequence = executor.GetState().sequence;
  WaitFor([&] { return executor.GetState().sequence > sequence + 6; },
          "stale end was not polled");
  Expect(executor.GetCommand(stopped).value().state == robot::CommandState::kRunning,
         "previous RPL_ENDED was mistaken for this execution's success");
  program_state = RPL_RUN;
  WaitFor([&] { return executor.GetState().program_running; }, "run was not observed");
  program_state = RPL_STOPPED;
  wait_command(stopped, robot::CommandState::kStopped);

  const auto ended = start_program("start-then-end");
  program_state = RPL_RUN;
  WaitFor([&] { return executor.GetState().program_running; }, "second run was not observed");
  program_state = RPL_ENDED;
  wait_command(ended, robot::CommandState::kSucceeded);

  const auto failed = start_program("start-then-fail");
  program_state = RPL_ERROR;
  wait_command(failed, robot::CommandState::kFailed);
  executor.Shutdown();
}

}  // namespace

int main() {
  robot::EfortDriver driver;
  auto state = driver.ReadState();
  Expect(state.ok() && !state.value().connected, "expected disconnected snapshot");
  Expect(driver.Stop(robot::StopMode::kControlled).code() == robot::StatusCode::kUnavailable,
         "disconnected Stop must not fall back to the default SDK device");

  robot::ConnectionOptions options;
  options.address = "0.0.0.0";
  Expect(!driver.Connect(options).ok(), "unspecified controller address accepted");
  options.address = "127.0.0.1";
  options.expected_model = "ER150-2700";
  Expect(!driver.Connect(options).ok() && !connected && releases == 0,
         "model mismatch must disconnect without changing API control");
  options.expected_model = "ER7-900";
  Expect(driver.Connect(options).ok(), "connect failed");
  moving = true;
  state = driver.ReadState();
  Expect(state.ok() && state.value().moving && !state.value().api_control,
         "all-mode motion and local control ownership must be reflected in snapshot");
  Expect(!driver.PowerOn().ok(), "external API enable must not grant local control");
  Expect(driver.Disconnect().ok() && releases == 0 && api_enabled,
         "read-only disconnect changed controller API control");

  Expect(driver.Connect(options).ok(), "reconnect failed");
  key_mode = ROBOX_MODE_MANUAL;
  Expect(driver.Stop(robot::StopMode::kPowerOffRequest).ok() && manual_power_offs == 1,
         "explicit power-off Stop must remain available without a local acquire");
  Expect(driver.AcquireControl().ok(), "acquire failed");
  moving = false;
  Expect(!driver.PowerOn().ok() && automatic_power_ons == 0, "manual remote power-on");
  Expect(driver.SetGlobalSpeed(20).ok() && !driver.SetGlobalSpeed(21).ok() &&
             speed_ratio == 20,
         "prevent setting a speed above 20 percent in T1");
  Expect(driver.PowerOff().ok() && manual_power_offs == 2, "manual power-off");
  key_mode = ROBOX_MODE_MANUFAST;
  Expect(driver.Stop(robot::StopMode::kPowerOffRequest).ok() && manual_power_offs == 3,
         "manual-fast power-off request");
  key_mode_result = ERROR_CONNECTION_BROKEN;
  Expect(driver.PowerOff().vendor_code() == ERROR_CONNECTION_BROKEN,
         "key mode query error must propagate");
  key_mode_result = ERROR_OK;
  key_mode = ROBOX_MODE_AUTO;
  Expect(driver.SetGlobalSpeed(21).ok() && speed_ratio == 21, "automatic speed range");
  Expect(driver.PowerOn().ok() && automatic_power_ons == 1, "automatic power-on");
  Expect(driver.PowerOff().ok() && automatic_power_offs == 1, "automatic power-off");

  Expect(!driver.StartProgram().ok(), "a program was started before load");
  Expect(driver.LoadProgram("approved.xpl").ok() && last_wait_flag, "load did not wait");
  Expect(driver.StartProgram().ok() && started_program == "approved.xpl",
         "start must explicitly name the successfully loaded file");
  const auto load_error = driver.LoadProgram("missing.xpl");
  Expect(load_error.code() == robot::StatusCode::kNotFound &&
             load_error.vendor_code() == ERROR_THIRD_FILE_NOTEXIST &&
             !driver.StartProgram().ok(),
         "failed load must invalidate the previous program");
  Expect(driver.LoadProgram("approved.xpl").ok(), "reload failed");
  Expect(driver.ReleaseControl().ok() && releases == 1, "release failed");
  Expect(driver.Disconnect().ok() && releases == 1, "control released twice");
  Expect(driver.Connect(options).ok() && driver.AcquireControl().ok() &&
             !driver.StartProgram().ok(),
         "program selection survived disconnect");
  api_enabled = false;
  state = driver.ReadState();
  Expect(state.ok() && !state.value().api_control, "controller revoked API control");
  api_enabled = true;
  state = driver.ReadState();
  Expect(state.ok() && !state.value().api_control && !driver.PowerOn().ok(),
         "an external API-enable must not restore revoked ownership");
  Expect(driver.AcquireControl().ok(), "reacquire failed");
  Expect(driver.Disconnect().ok() && releases == 2,
         "disconnect did not release owned control");
  program_state = RPL_RUN;
  moving = true;
  api_enabled = true;
  robot::CommandExecutor observer(std::make_unique<robot::EfortDriver>(), {});
  const int initial_stop_queries = stop_state_queries;
  Expect(observer.Start(options).ok() && observer.GetState().program_running,
         "failed to observe externally running program");
  observer.Shutdown();
  Expect(stop_state_queries == initial_stop_queries && stopped_programs == 0 &&
             releases == 2 && api_enabled,
         "shutting down an observer must not stop the external program or release control");
  moving = false;
  CheckStopCancelsQueuedJog(options);
  CheckProgramResults(options);
}
