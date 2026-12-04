#include <unistd.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <string>
#include <thread>

#include "robot/control/command_executor.h"
#include "robot/control/control_lease.h"
#include "robot/config/config_loader.h"
#include "robot/control/state_machine.h"
#include "mock_driver.h"
#include "robot/control/command_guard.h"

namespace {

int g_failures = 0;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    ++g_failures;
    std::cerr << "FAIL: " << message << '\n';
  }
}

robot::CommandRequest BasicRequest(robot::CommandType type,
                                   const std::string& client_id,
                                   const std::string& lease_id,
                                   const std::string& key) {
  robot::CommandRequest request;
  request.type = type;
  request.client_id = client_id;
  request.lease_id = lease_id;
  request.idempotency_key = key;
  request.timeout = std::chrono::seconds(2);
  return request;
}

bool WaitForCommand(robot::CommandExecutor* executor, std::uint64_t command_id,
                    robot::CommandState expected,
                    std::chrono::milliseconds timeout =
                        std::chrono::milliseconds(1500)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    const robot::StatusOr<robot::CommandRecord> command =
        executor->GetCommand(command_id);
    if (command.ok() && command.value().state == expected) {
      return true;
    }
    if (command.ok() &&
        (command.value().state == robot::CommandState::kFailed ||
         command.value().state == robot::CommandState::kTimedOut)) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

bool WaitForState(robot::CommandExecutor* executor,
                  robot::RobotLifecycleState expected,
                  std::chrono::milliseconds timeout =
                      std::chrono::milliseconds(1000)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (executor->GetState().lifecycle == expected) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

robot::SafetyPolicy TestSafetyPolicy() {
  robot::SafetyPolicy policy;
  policy.motion_enabled = true;
  policy.program_execution_enabled = true;
  policy.joint_limits_verified = true;
  policy.cartesian_workspace_verified = true;
  policy.maximum_joint_speed_percent = 50;
  policy.maximum_manual_speed_percent = 20;
  policy.maximum_linear_speed_mm_per_second = 1000;
  policy.joint_limits.resize(6);
  for (robot::JointLimit& limit : policy.joint_limits) {
    limit.minimum_deg = -360.0;
    limit.maximum_deg = 360.0;
  }
  policy.cartesian_workspace = {-10000.0, 10000.0, -10000.0,
                                10000.0, -10000.0, 10000.0};
  policy.writable_digital_outputs = {0, 1, 2};
  policy.approved_programs = {"mock-program"};
  return policy;
}

void TestYamlConfiguration() {
  const auto config =
      robot::LoadServiceConfig("config/robots/er7_900.yaml");
  Expect(config.ok(), "ER7-900 YAML example should load");
  if (!config.ok()) {
    return;
  }
  Expect(config.value().connection.robot_id == "er7-900-01",
         "YAML robot ID should be loaded");
  Expect(config.value().connection.expected_model == "ER7-900",
         "YAML robot model should be loaded");
  Expect(config.value().connection.address == "192.168.1.12" &&
             config.value().connection.expected_axis_count == 6,
         "ER7-900 profile should select the EC2-C factory LAN address");
  Expect(config.value().safety_policy.motion_enabled,
         "ER7-900 configuration should enable motion");
  const std::array<robot::JointLimit, 6> travel = {{
      {-170, 170}, {-135, 100}, {-75, 200},
      {-190, 190}, {-120, 120}, {-360, 360},
  }};
  const auto& limits = config.value().safety_policy.joint_limits;
  Expect(limits.size() == travel.size(), "ER7-900 profile should load six joint ranges");
  if (limits.size() == travel.size()) {
    for (std::size_t i = 0; i < travel.size(); ++i) {
      Expect(limits[i].minimum_deg == travel[i].minimum_deg &&
                 limits[i].maximum_deg == travel[i].maximum_deg,
             "ER7-900 profile should load the published J" +
                 std::to_string(i + 1) + " travel");
    }
  }
  Expect(config.value().safety_policy.maximum_manual_speed_percent == 20,
         "EFORT low-speed mode override should be capped at 20 percent");
  const auto mock =
      robot::LoadServiceConfig("config/robots/mock.yaml");
  Expect(mock.ok() && mock.value().driver_name == "mock",
         "mock YAML example should load its driver selection");
}

void TestEfortProfileLimits() {
  std::ifstream input("config/robots/er7_900.yaml");
  const std::string profile((std::istreambuf_iterator<char>(input)), {});
  const std::string heading = "  joint_limits_deg:\n";
  const auto section = profile.find(heading);
  Expect(section != std::string::npos, "ER7-900 profile needs a joint limits list");
  if (section == std::string::npos) return;
  const std::string list_item = "    - ";
  auto after_limits = section + heading.size();
  while (profile.compare(after_limits, list_item.size(), list_item) == 0) {
    const auto newline = profile.find('\n', after_limits);
    after_limits = newline == std::string::npos ? profile.size() : newline + 1;
  }
  char path[] = "/tmp/robot-er7-config-XXXXXX";
  const int fd = mkstemp(path);
  Expect(fd >= 0, "temporary profile should be writable");
  if (fd < 0) return;
  close(fd);
  const auto load = [&](const std::string& settings) {
    std::string yaml = profile;
    yaml.replace(section, after_limits - section, settings);
    std::ofstream output(path);
    output << yaml;
    output.close();
    return robot::LoadServiceConfig(path).ok();
  };
  const std::string joint_limits = "  joint_limits_deg:\n";
  const std::string first_three =
      "    - -170:170\n    - -135:100\n    - -75:200\n";
  const std::string last_three =
      "    - -190:190\n    - -120:120\n    - -360:360\n";
  const std::string published_limits = joint_limits + first_three + last_three;
  Expect(load(published_limits),
         "limits exactly at the published six-axis travel should load");
  Expect(load(joint_limits + "    - -10:10\n    - -20:5\n    - 0:100\n" +
              last_three),
         "the site may narrow the published joint travel");
  Expect(!load(joint_limits + "    - -170:170\n    - -100:135\n    - -75:200\n" +
               last_three),
         "swapping J2 travel directions must fail configuration");
  Expect(!load(joint_limits + "    - -170:170\n    - -135:100\n    - -200:75\n" +
               last_three),
         "swapping J3 travel directions must fail configuration");
  Expect(load(published_limits + "  writable_digital_outputs: [0, 175]\n") &&
             !load(published_limits + "  writable_digital_outputs: [176]\n"),
         "EFORT digital output indexes should be in [0, 175]");
  std::remove(path);
}

void TestStateMachine() {
  robot::RobotSnapshot snapshot;
  Expect(robot::DeriveLifecycleState(snapshot) ==
             robot::RobotLifecycleState::kDisconnected,
         "disconnected state should be derived");
  snapshot.connected = true;
  snapshot.api_control = true;
  snapshot.servo_on = true;
  snapshot.controller_mode = robot::ControllerMode::kManual;
  Expect(robot::DeriveLifecycleState(snapshot) ==
             robot::RobotLifecycleState::kStandby,
         "manual mode should remain in standby for remote motion");
  snapshot.controller_mode = robot::ControllerMode::kAutomatic;
  Expect(robot::DeriveLifecycleState(snapshot) ==
             robot::RobotLifecycleState::kReady,
         "ready state should be derived");
  snapshot.moving = true;
  Expect(robot::DeriveLifecycleState(snapshot) ==
             robot::RobotLifecycleState::kExecuting,
         "executing state should be derived");
  snapshot.emergency_stop = true;
  Expect(robot::DeriveLifecycleState(snapshot) ==
             robot::RobotLifecycleState::kEmergencyStop,
         "emergency stop should have highest priority");
}

void TestControlLease() {
  robot::ControlLeaseManager leases(std::chrono::milliseconds(20));
  const auto first = leases.Acquire("client-a");
  Expect(first.ok(), "first client should acquire the lease");
  const auto owner = leases.Query(first.value().id, "client-a");
  Expect(owner.ok() && owner.value().expires_at == first.value().expires_at &&
             owner.value().expires_at_utc == first.value().expires_at_utc,
         "querying an owned lease should return its original expiry");
  Expect(leases.Query(first.value().id, "client-b").status().code() ==
             robot::StatusCode::kPermissionDenied &&
             leases.Query("wrong-lease", "client-a").status().code() ==
                 robot::StatusCode::kPermissionDenied,
         "both owner identity and lease ID should be required for a query");
  Expect(!leases.Acquire("client-b").ok(),
         "second client should not acquire an active lease");
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  Expect(!leases.IsValid(first.value().id, "client-a"),
         "expired lease should be invalid");
  Expect(leases.Query(first.value().id, "client-a").status().code() ==
             robot::StatusCode::kPermissionDenied,
         "a query should not return or renew an expired lease");
  Expect(leases.Acquire("client-b").ok(),
         "another client should acquire after expiry");
}

void TestCommandGuard() {
  robot::CommandGuard guard(TestSafetyPolicy());
  robot::RobotSnapshot snapshot;
  snapshot.connected = true;
  snapshot.api_control = true;
  snapshot.servo_on = true;
  snapshot.speed_ratio = 50;
  snapshot.controller_mode = robot::ControllerMode::kAutomatic;
  snapshot.lifecycle = robot::RobotLifecycleState::kReady;
  snapshot.axis_count = 6;

  robot::CommandRequest request;
  request.type = robot::CommandType::kMoveJ;
  robot::MoveJPayload payload;
  payload.target.position.degrees.resize(6);
  payload.profile.speed_percent = 10;
  request.payload = payload;
  Expect(guard.Validate(request, snapshot, true, false).ok(),
         "valid MoveJ should pass the command guard");
  std::get<robot::MoveJPayload>(request.payload)
      .target.position.degrees[0] = 500.0;
  Expect(!guard.Validate(request, snapshot, true, false).ok(),
         "out-of-range MoveJ should be rejected");

  request.type = robot::CommandType::kMoveL;
  robot::MoveLPayload linear;
  linear.profile.speed_mm_per_second = 100;
  request.payload = linear;
  Expect(guard.Validate(request, snapshot, true, false).ok(),
         "MoveL inside the verified workspace should pass");

  auto policy = TestSafetyPolicy();
  policy.motion_enabled = false;
  const auto disabled =
      robot::CommandGuard(policy).Validate(request, snapshot, true, false);
  Expect(disabled.code() == robot::StatusCode::kFailedPrecondition &&
             disabled.message().find("limits.motion_enabled") != std::string::npos,
         "MoveL with six verified ranges should identify the disabled motion switch");
  policy.motion_enabled = true;
  policy.joint_limits_verified = false;
  const auto unverified =
      robot::CommandGuard(policy).Validate(request, snapshot, true, false);
  Expect(unverified.code() == robot::StatusCode::kFailedPrecondition &&
             unverified.message().find("limits.joint_limits_deg") != std::string::npos,
         "MoveL with unverified ranges should identify the joint limit setting");

  snapshot.axis_count = 7;
  const auto mismatch = guard.Validate(request, snapshot, true, false);
  Expect(mismatch.code() == robot::StatusCode::kFailedPrecondition &&
             (mismatch.message().find("limits.joint_limits_deg") != std::string::npos ||
              mismatch.message().find("controller axis count") != std::string::npos),
         "MoveL should identify the mismatch between joint ranges and controller axis count");
  snapshot.axis_count = 6;

  std::get<robot::MoveLPayload>(request.payload).target.pose.x_mm = 20000.0;
  Expect(!guard.Validate(request, snapshot, true, false).ok(),
         "MoveL outside the verified workspace should be rejected");
  linear.target.pose.configuration = 8;
  linear.target.pose.joint_4_turn = -8;
  linear.target.pose.joint_6_turn = 7;
  request.payload = linear;
  Expect(guard.Validate(request, snapshot, true, false).ok(),
         "SDK configuration and turn boundaries should pass the pose check");
  linear.target.pose.configuration = 9;
  request.payload = linear;
  Expect(!guard.Validate(request, snapshot, true, false).ok(),
         "MoveL should reject a configuration beyond CFG8");
  request.type = robot::CommandType::kMoveC;
  robot::MoveCPayload circular;
  circular.target.via.joint_1_turn = -9;
  request.payload = circular;
  Expect(!guard.Validate(request, snapshot, true, false).ok(),
         "MoveC should reject an invalid via-point turn");
  circular.target.via.joint_1_turn = 0;
  circular.target.target.joint_6_turn = 8;
  request.payload = circular;
  Expect(!guard.Validate(request, snapshot, true, false).ok(),
         "MoveC should reject an invalid end-point turn");

  request.type = robot::CommandType::kSetGlobalSpeed;
  request.payload = robot::SpeedPayload{51};
  Expect(!guard.Validate(request, snapshot, true, false).ok(),
         "global speed above the site limit should be rejected");

  request.type = robot::CommandType::kPowerOff;
  Expect(!guard.Validate(request, snapshot, true, false).ok(),
         "commands without payloads should reject an unexpected payload");

  request.type = robot::CommandType::kJog;
  request.payload = robot::JogCommand{};
  Expect(!guard.Validate(request, snapshot, true, false).ok(),
         "jog should not start in automatic mode");
  snapshot.controller_mode = robot::ControllerMode::kManual;
  Expect(!guard.Validate(request, snapshot, true, false).ok(),
         "T1 jog above 20 percent should be rejected even when the site permits 50");
  snapshot.speed_ratio = 20;
  Expect(guard.Validate(request, snapshot, true, false).ok(),
         "T1 jog at 20 percent should pass");
  request.type = robot::CommandType::kSetGlobalSpeed;
  request.payload = robot::SpeedPayload{21};
  Expect(!guard.Validate(request, snapshot, true, false).ok(),
         "T1 global speed should respect the mode-specific limit");

  snapshot.controller_mode = robot::ControllerMode::kAutomatic;
  Expect(guard.Validate(request, snapshot, true, false).ok(),
         "automatic mode should accept a speed inside the site limit");
  snapshot.lifecycle = robot::RobotLifecycleState::kPaused;
  snapshot.paused = true;
  request.type = robot::CommandType::kResume;
  request.payload = std::monostate{};
  Expect(guard.Validate(request, snapshot, true, false).ok(),
         "a safely paused automatic motion should be resumable");
  Expect(!robot::CommandGuard(robot::SafetyPolicy{}).Validate(
             request, snapshot, true, false).ok(),
         "resume should respect the motion enable policy");
  snapshot.servo_on = false;
  Expect(!guard.Validate(request, snapshot, true, false).ok(),
         "resume should reject a paused robot that has lost servo power");
  snapshot.servo_on = true;
  snapshot.paused = false;
  snapshot.lifecycle = robot::RobotLifecycleState::kReady;
  request.type = robot::CommandType::kLoadProgram;
  request.payload = robot::ProgramPayload{"unapproved-program"};
  Expect(!guard.Validate(request, snapshot, true, false).ok(),
         "program outside the approved list should be rejected");
  request.payload = robot::ProgramPayload{"mock-program"};
  Expect(guard.Validate(request, snapshot, true, false).ok(),
         "approved program should pass the command guard");
}

void TestCommandExecutor() {
  auto driver = std::make_unique<robot::MockDriver>(
      std::chrono::milliseconds(300));
  robot::MockDriver* const mock_driver = driver.get();
  robot::ExecutorOptions options;
  options.state_poll_interval = std::chrono::milliseconds(10);
  options.motion_start_grace = std::chrono::milliseconds(50);
  robot::CommandExecutor executor(std::move(driver), TestSafetyPolicy(),
                                  options);

  robot::ConnectionOptions connection;
  connection.robot_id = "test-robot";
  connection.address = "mock://test";
  connection.expected_model = "ER7-900";
  Expect(executor.Start(connection).ok(), "mock executor should start");

  const std::string client_id = "test-client";
  const auto lease = executor.AcquireControlLease(client_id);
  Expect(lease.ok(), "test client should acquire a lease");
  if (!lease.ok()) {
    executor.Shutdown();
    return;
  }

  auto acquire = BasicRequest(robot::CommandType::kAcquireControl, client_id,
                              lease.value().id, "acquire-control");
  const auto acquire_id = executor.Submit(acquire);
  Expect(acquire_id.ok(), "API control command should be accepted");
  Expect(acquire_id.ok() &&
             WaitForCommand(&executor, acquire_id.value(),
                            robot::CommandState::kSucceeded),
         "API control command should succeed");

  auto power = BasicRequest(robot::CommandType::kPowerOn, client_id,
                            lease.value().id, "power-on");
  const auto api_control_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(1);
  while (!executor.GetState().api_control &&
         std::chrono::steady_clock::now() < api_control_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  Expect(executor.GetState().api_control,
         "mock state should report API control");
  const auto power_id = executor.Submit(power);
  Expect(power_id.ok(), "power-on command should be accepted");
  Expect(power_id.ok() &&
             WaitForCommand(&executor, power_id.value(),
                            robot::CommandState::kSucceeded),
         "power-on command should succeed");
  Expect(WaitForState(&executor, robot::RobotLifecycleState::kReady),
         "mock robot should become ready");

  const auto unloaded_program_id = executor.Submit(BasicRequest(
      robot::CommandType::kStartProgram, client_id, lease.value().id,
      "start-unloaded-program"));
  Expect(!unloaded_program_id.ok(),
         "starting a program not loaded by this service should be rejected");

  auto move = BasicRequest(robot::CommandType::kMoveJ, client_id,
                           lease.value().id, "move-j-1");
  robot::MoveJPayload move_payload;
  move_payload.target.position.degrees = {0.0, -10.0, 20.0,
                                          0.0, 30.0, 0.0};
  move_payload.profile.speed_percent = 10;
  move.payload = move_payload;
  const auto move_id = executor.Submit(move);
  Expect(move_id.ok(), "MoveJ command should be accepted");
  const auto retry_id = executor.Submit(move);
  Expect(retry_id.ok() && move_id.ok() && retry_id.value() == move_id.value(),
         "idempotent MoveJ retry should return the original command id");
  std::get<robot::MoveJPayload>(move.payload)
      .target.position.degrees[0] = 1.0;
  Expect(!executor.Submit(move).ok(),
         "same idempotency key with a different payload should be rejected");
  Expect(move_id.ok() &&
             WaitForCommand(&executor, move_id.value(),
                            robot::CommandState::kSucceeded),
         "MoveJ command should complete");

  auto load_program = BasicRequest(robot::CommandType::kLoadProgram,
                                   client_id, lease.value().id,
                                   "load-program");
  load_program.payload = robot::ProgramPayload{"mock-program"};
  const auto load_program_id = executor.Submit(load_program);
  Expect(load_program_id.ok() &&
             WaitForCommand(&executor, load_program_id.value(),
                            robot::CommandState::kSucceeded),
         "program load should complete");

  auto start_program = BasicRequest(robot::CommandType::kStartProgram,
                                    client_id, lease.value().id,
                                    "start-program");
  const auto start_program_id = executor.Submit(start_program);
  Expect(start_program_id.ok(), "program start should be accepted");
  Expect(WaitForState(&executor, robot::RobotLifecycleState::kExecuting),
         "running program should enter executing state");
  Expect(start_program_id.ok() &&
             WaitForCommand(&executor, start_program_id.value(),
                            robot::CommandState::kSucceeded),
         "program command should complete when the program ends");

  auto jog = BasicRequest(robot::CommandType::kJog, client_id,
                          lease.value().id, "jog-without-heartbeat");
  mock_driver->SetControllerMode(robot::ControllerMode::kManual);
  const auto manual_mode_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(1);
  while (executor.GetState().controller_mode !=
             robot::ControllerMode::kManual &&
         std::chrono::steady_clock::now() < manual_mode_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  robot::JogCommand jog_payload;
  jog_payload.axis = 1;
  jog_payload.start = true;
  jog.payload = jog_payload;
  const auto jog_id = executor.Submit(jog);
  Expect(jog_id.ok(), "jog command should be accepted");
  Expect(jog_id.ok() &&
             WaitForCommand(&executor, jog_id.value(),
                            robot::CommandState::kSucceeded),
         "jog start command should succeed");
  Expect(WaitForState(&executor, robot::RobotLifecycleState::kExecuting),
         "jog should enter executing state");
  Expect(WaitForState(&executor, robot::RobotLifecycleState::kStandby),
         "jog should stop after its heartbeat expires");

  mock_driver->SetControllerMode(robot::ControllerMode::kAutomatic);
  const auto automatic_mode_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(1);
  while (executor.GetState().controller_mode !=
             robot::ControllerMode::kAutomatic &&
         std::chrono::steady_clock::now() < automatic_mode_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  Expect(WaitForState(&executor, robot::RobotLifecycleState::kReady),
         "automatic mode should restore the ready state");

  auto deadline_move = BasicRequest(robot::CommandType::kMoveJ, client_id,
                                    lease.value().id, "queue-deadline-move");
  deadline_move.payload = move_payload;
  const auto deadline_move_id = executor.Submit(deadline_move);
  Expect(deadline_move_id.ok(), "deadline test motion should be accepted");
  Expect(WaitForState(&executor, robot::RobotLifecycleState::kExecuting),
         "deadline test motion should start");
  auto queued_speed = BasicRequest(robot::CommandType::kSetGlobalSpeed,
                                   client_id, lease.value().id,
                                   "queued-command-deadline");
  queued_speed.payload = robot::SpeedPayload{10};
  queued_speed.timeout = std::chrono::milliseconds(50);
  const auto queued_speed_id = executor.Submit(queued_speed);
  Expect(queued_speed_id.ok(), "short-lived queued command should be accepted");
  Expect(queued_speed_id.ok() &&
             WaitForCommand(&executor, queued_speed_id.value(),
                            robot::CommandState::kTimedOut),
         "queued command should time out before execution");
  Expect(deadline_move_id.ok() &&
             WaitForCommand(&executor, deadline_move_id.value(),
                            robot::CommandState::kSucceeded),
         "deadline test motion should still complete");

  auto lease_release_move = BasicRequest(
      robot::CommandType::kMoveJ, client_id, lease.value().id,
      "move-stopped-by-lease-release");
  lease_release_move.payload = move_payload;
  const auto lease_release_move_id = executor.Submit(lease_release_move);
  Expect(lease_release_move_id.ok(),
         "motion before lease release should be accepted");
  Expect(WaitForState(&executor, robot::RobotLifecycleState::kExecuting),
         "motion should start before releasing its lease");
  Expect(executor.ReleaseControlLease(lease.value().id, client_id).ok(),
         "lease release should succeed");
  Expect(lease_release_move_id.ok() &&
             WaitForCommand(&executor, lease_release_move_id.value(),
                            robot::CommandState::kStopped),
         "releasing the active lease should stop its motion");

  executor.Shutdown();
}

void TestShutdownCompletesOutstandingCommands() {
  auto driver = std::make_unique<robot::MockDriver>(
      std::chrono::seconds(2));
  robot::ExecutorOptions options;
  options.state_poll_interval = std::chrono::milliseconds(10);
  options.motion_start_grace = std::chrono::milliseconds(50);
  robot::CommandExecutor executor(std::move(driver), TestSafetyPolicy(),
                                  options);

  robot::ConnectionOptions connection;
  connection.robot_id = "shutdown-test-robot";
  connection.address = "mock://shutdown-test";
  connection.expected_model = "ER7-900";
  Expect(executor.Start(connection).ok(), "shutdown executor should start");

  const std::string client_id = "shutdown-test-client";
  const auto lease = executor.AcquireControlLease(client_id);
  Expect(lease.ok(), "shutdown test client should acquire a lease");
  if (!lease.ok()) {
    executor.Shutdown();
    return;
  }

  const auto acquire_id = executor.Submit(BasicRequest(
      robot::CommandType::kAcquireControl, client_id, lease.value().id,
      "shutdown-acquire-control"));
  Expect(acquire_id.ok() &&
             WaitForCommand(&executor, acquire_id.value(),
                            robot::CommandState::kSucceeded),
         "shutdown test should acquire API control");

  const auto api_control_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(1);
  while (!executor.GetState().api_control &&
         std::chrono::steady_clock::now() < api_control_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  const auto power_id = executor.Submit(BasicRequest(
      robot::CommandType::kPowerOn, client_id, lease.value().id,
      "shutdown-power-on"));
  Expect(power_id.ok() &&
             WaitForCommand(&executor, power_id.value(),
                            robot::CommandState::kSucceeded),
         "shutdown test should power on");
  Expect(WaitForState(&executor, robot::RobotLifecycleState::kReady),
         "shutdown test robot should become ready");

  auto move = BasicRequest(robot::CommandType::kMoveJ, client_id,
                           lease.value().id, "shutdown-move");
  robot::MoveJPayload move_payload;
  move_payload.target.position.degrees.resize(6);
  move_payload.profile.speed_percent = 10;
  move.payload = move_payload;
  const auto move_id = executor.Submit(move);
  Expect(move_id.ok(), "shutdown motion should be accepted");
  Expect(WaitForState(&executor, robot::RobotLifecycleState::kExecuting),
         "shutdown motion should start");

  auto set_speed = BasicRequest(robot::CommandType::kSetGlobalSpeed,
                                client_id, lease.value().id,
                                "shutdown-queued-speed");
  set_speed.payload = robot::SpeedPayload{10};
  const auto set_speed_id = executor.Submit(set_speed);
  Expect(set_speed_id.ok(), "command behind motion should be queued");

  executor.Shutdown();
  const auto stopped_motion =
      move_id.ok() ? executor.GetCommand(move_id.value())
                   : robot::StatusOr<robot::CommandRecord>(
                         robot::Status(robot::StatusCode::kNotFound,
                                       "move command was not submitted"));
  Expect(stopped_motion.ok() &&
             stopped_motion.value().state == robot::CommandState::kStopped,
         "shutdown should mark active motion as stopped");
  const auto cancelled_command =
      set_speed_id.ok()
          ? executor.GetCommand(set_speed_id.value())
          : robot::StatusOr<robot::CommandRecord>(
                robot::Status(robot::StatusCode::kNotFound,
                              "speed command was not submitted"));
  Expect(cancelled_command.ok() &&
             cancelled_command.value().state ==
                 robot::CommandState::kCancelled,
         "shutdown should cancel queued commands");
}

void TestWatchdogStopRetry() {
  using namespace std::chrono_literals;
  auto driver = std::make_unique<robot::MockDriver>();
  auto* mock = driver.get();
  robot::ExecutorOptions options;
  options.state_poll_interval = 10ms;
  options.jog_heartbeat_timeout = 200ms;
  robot::CommandExecutor executor(std::move(driver), TestSafetyPolicy(), options);
  robot::ConnectionOptions connection;
  connection.address = "mock://watchdog-retry";
  const auto started = executor.Start(connection);
  Expect(started.ok(), "watchdog executor should start");
  if (!started.ok()) {
    return;
  }

  Expect(mock->AcquireControl().ok() && mock->PowerOn().ok(),
         "prepare the mock controller for jog");
  mock->SetControllerMode(robot::ControllerMode::kManual);
  const auto deadline = std::chrono::steady_clock::now() + 1s;
  while (executor.GetState().controller_mode != robot::ControllerMode::kManual &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(5ms);
  }
  const auto lease = executor.AcquireControlLease("watchdog-test");
  Expect(lease.ok(), "watchdog test should obtain lease");
  if (!lease.ok()) {
    return;
  }
  auto jog = BasicRequest(robot::CommandType::kJog, "watchdog-test",
                          lease.value().id, "watchdog-jog");
  jog.payload = robot::JogCommand{};
  const auto id = executor.Submit(jog);
  Expect(id.ok(), "watchdog test should accept jog");
  if (!id.ok()) {
    return;
  }
  Expect(WaitForCommand(&executor, id.value(), robot::CommandState::kSucceeded),
         "watchdog test should start jog");

  Expect(mock->Disconnect().ok(), "simulate loss of the controller connection");
  Expect(WaitForState(&executor, robot::RobotLifecycleState::kDisconnected),
         "executor should observe the disconnect before the watchdog expires");
  const auto stop_id = id.value() + 1;
  bool saw_failed_attempt = false;
  const auto retry_deadline = std::chrono::steady_clock::now() + 2s;
  while (std::chrono::steady_clock::now() < retry_deadline) {
    const auto stop = executor.GetCommand(stop_id);
    if (stop.ok() && stop.value().result.message() == "robot is not connected") {
      saw_failed_attempt = true;
      break;
    }
    std::this_thread::sleep_for(5ms);
  }
  Expect(saw_failed_attempt, "watchdog stop should record a disconnected attempt");
  Expect(mock->Connect(connection).ok(), "restore mock controller connection");
  Expect(WaitForCommand(&executor, stop_id, robot::CommandState::kSucceeded),
         "same watchdog stop should succeed after reconnection");
  Expect(!executor.GetCommand(stop_id + 1).ok(), "retry must reuse one stop record");
}

}  // namespace

int main() {
  TestYamlConfiguration();
  TestEfortProfileLimits();
  TestStateMachine();
  TestControlLease();
  TestCommandGuard();
  TestCommandExecutor();
  TestWatchdogStopRetry();
  TestShutdownCompletesOutstandingCommands();
  if (g_failures == 0) {
    std::cout << "All robot-manager tests passed\n";
    return EXIT_SUCCESS;
  }
  std::cerr << g_failures << " test(s) failed\n";
  return EXIT_FAILURE;
}
