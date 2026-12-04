// 独立框架 CLI：直接组装驱动和 CommandExecutor，不依赖 robot-manager 守护进程
// 或任何传输协议。用于在没有 gRPC 服务的环境下手动驱动、验证和诊断。
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#include "robot/config/config_loader.h"
#include "robot/control/command_executor.h"
#include "robot/control/command_guard.h"
#include "robot/control/state_machine.h"
#include "robot/types/source_location.h"
#include "robot/version.h"
#ifdef ROBOT_HAS_MOCK
#include "mock_driver.h"
#endif
#ifdef ROBOT_HAS_EFORT
#include "efort_driver.h"
#endif

namespace {

volatile std::sig_atomic_t g_stop_requested = 0;

void HandleSignal(int) { g_stop_requested = 1; }

void PrintUsage(const char* program) {
  std::cerr
      << "Usage:\n"
      << "  " << program << " version\n"
      << "  " << program << " state <config-path>\n"
      << "  " << program
      << " movej <config-path> <j1> <j2> <j3> <j4> <j5> <j6> [speed-percent]\n"
      << "\n"
      << "Uses the framework directly (driver + CommandExecutor); it does\n"
      << "not contact a running robot-manager and does not use gRPC.\n";
}

void PrintVersion() {
  std::cout << "robotsh " << ROBOT_VERSION_STRING << '\n'
            << "git: " << ROBOT_GIT_COMMIT_HASH << " (" << ROBOT_GIT_BRANCH
            << ")\n"
            << "built: " << ROBOT_BUILD_DATE << ' ' << ROBOT_BUILD_TIME
            << " with " << ROBOT_COMPILER_INFO << '\n';
}

std::unique_ptr<robot::IRobotDriver> CreateDriver(
    const std::string& driver_name) {
#ifdef ROBOT_HAS_MOCK
  if (driver_name == "mock") {
    return std::make_unique<robot::MockDriver>();
  }
#endif
#ifdef ROBOT_HAS_EFORT
  if (driver_name == "efort") {
    return std::make_unique<robot::EfortDriver>();
  }
#endif
  return nullptr;
}

int PrintState(const std::string& config_path) {
  const robot::StatusOr<robot::ServiceConfig> config =
      robot::LoadServiceConfig(config_path);
  if (!config.ok()) {
    std::cerr << config.status() << '\n';
    return 2;
  }
  std::unique_ptr<robot::IRobotDriver> driver =
      CreateDriver(config.value().driver_name);
  if (driver == nullptr) {
    std::cerr << "driver '" << config.value().driver_name
              << "' is unavailable in this build "
              << robot::SourceLocation::Current() << '\n';
    return 2;
  }
  const auto connected = driver->Connect(config.value().connection);
  if (!connected.ok()) {
    std::cerr << "connect: " << connected
              << " (vendor_code=" << connected.vendor_code() << ")\n";
    return 1;
  }
  // 只读诊断直接取一次快照并断开，避免触发控制执行器的停机流程。
  const auto snapshot = driver->ReadState();
  const auto disconnected = driver->Disconnect();
  if (!snapshot.ok() || !disconnected.ok()) {
    const auto& error = snapshot.ok() ? disconnected : snapshot.status();
    std::cerr << error << " (vendor_code=" << error.vendor_code() << ")\n";
    return 1;
  }
  const auto& state = snapshot.value();
  std::cout << "robot_id=" << config.value().connection.robot_id
            << " model=" << state.controller_model
            << " state=" << robot::LifecycleStateName(state.lifecycle)
            << " connected=" << state.connected
            << " servo=" << state.servo_on << " moving=" << state.moving
            << " alarm=" << state.alarm_active
            << " source=" << robot::SourceLocation::Current() << '\n';
  return state.connected ? 0 : 1;
}

bool WaitSnapshot(robot::CommandExecutor& executor,
                  bool (*predicate)(const robot::RobotSnapshot&),
                  const char* description,
                  const std::function<bool()>& wait_next_poll) {
  // 命令校验基于轮询快照，提交下一条命令前先等状态可观测，
  // 与单元测试和集成指南要求的客户端行为一致。
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (std::chrono::steady_clock::now() < deadline) {
    if (g_stop_requested != 0) {
      return false;
    }
    if (predicate(executor.GetState())) {
      return true;
    }
    if (!wait_next_poll()) return false;
  }
  std::cerr << "timeout waiting for " << description << ' '
            << robot::SourceLocation::Current() << '\n';
  return false;
}

bool WaitDone(robot::CommandExecutor& executor, std::uint64_t command_id,
              const std::function<bool()>& wait_next_poll) {
  while (g_stop_requested == 0) {
    const auto record = executor.GetCommand(command_id);
    if (!record.ok()) {
      std::cerr << "get command: " << record.status() << '\n';
      return false;
    }
    switch (record.value().state) {
      case robot::CommandState::kSucceeded:
        return true;
      case robot::CommandState::kFailed:
      case robot::CommandState::kCancelled:
      case robot::CommandState::kTimedOut:
      case robot::CommandState::kStopped:
        std::cerr << "command did not succeed: "
                  << record.value().result << '\n';
        return false;
      case robot::CommandState::kQueued:
      case robot::CommandState::kRunning:
        break;
    }
    if (!wait_next_poll()) return false;
  }
  std::cerr << "interrupted; submitting stop "
            << robot::SourceLocation::Current() << '\n';
  return false;
}

int RunMoveJ(const std::string& config_path, int argc, char* argv[]) {
  robot::MoveJPayload payload;
  payload.target.position.degrees.resize(6);
  // 六个值都是绝对关节角。先完整解析每个参数，防止拼写错误被当作零位。
  for (int i = 0; i < 6; ++i) {
    const char* argument = argv[3 + i];
    char* end = nullptr;
    errno = 0;
    const double degrees = std::strtod(argument, &end);
    if (end == argument || *end != '\0' || errno == ERANGE ||
        !std::isfinite(degrees)) {
      std::cerr << "J" << i + 1 << " requires a finite angle in degrees "
                << robot::SourceLocation::Current() << '\n';
      return 2;
    }
    payload.target.position.degrees[static_cast<std::size_t>(i)] = degrees;
  }
  if (argc == 10) {
    char* end = nullptr;
    const long speed = std::strtol(argv[9], &end, 10);
    if (end == argv[9] || *end != '\0' || speed <= 0 || speed > 100) {
      std::cerr << "speed-percent must be in (0, 100] "
                << robot::SourceLocation::Current() << '\n';
      return 2;
    }
    payload.profile.speed_percent = static_cast<int>(speed);
  }

  const robot::StatusOr<robot::ServiceConfig> config =
      robot::LoadServiceConfig(config_path);
  if (!config.ok()) {
    std::cerr << config.status() << '\n';
    return 2;
  }
  if (!config.value().safety_policy.motion_enabled) {
    std::cerr << "MoveJ is disabled by the site configuration "
              << robot::SourceLocation::Current() << '\n';
    return 2;
  }
  // 在连接和上电前先拒绝不符合现场软限位或速度策略的目标。
  const auto target_status =
      robot::CommandGuard(config.value().safety_policy).ValidateMoveJ(payload);
  if (!target_status.ok()) {
    std::cerr << "MoveJ: " << target_status << '\n';
    return 2;
  }
  std::unique_ptr<robot::IRobotDriver> driver =
      CreateDriver(config.value().driver_name);
  if (driver == nullptr) {
    std::cerr << "driver '" << config.value().driver_name
              << "' is unavailable in this build "
              << robot::SourceLocation::Current() << '\n';
    return 2;
  }
  robot::CommandExecutor executor(std::move(driver),
                                  config.value().safety_policy,
                                  config.value().executor_options);
  const robot::Status start_status =
      executor.Start(config.value().connection);
  if (!start_status.ok()) {
    std::cerr << "failed to start robot service: " << start_status
              << " (vendor_code=" << start_status.vendor_code() << ")\n";
    return 1;
  }
  std::cout << "connected to " << config.value().connection.expected_model
            << " at " << config.value().connection.address << ' '
            << robot::SourceLocation::Current() << '\n';

  const auto lease = executor.AcquireControlLease("robotsh");
  if (!lease.ok()) {
    std::cerr << "lease: " << lease.status() << '\n';
    executor.Shutdown();
    return 1;
  }
  const std::chrono::steady_clock::duration ttl =
      config.value().executor_options.control_lease_ttl;
  // 等待上电和运动时也要续租，否则较慢的有效动作会触发租约超时停止。
  const auto half_ttl = ttl / 2;
  auto renew_at = lease.value().expires_at - half_ttl;
  const std::function<bool()> wait_next_poll = [&] {
    const auto next_poll = std::chrono::steady_clock::now() +
                           std::chrono::milliseconds(20);
    std::this_thread::sleep_until(std::min(next_poll, renew_at));
    if (std::chrono::steady_clock::now() >= renew_at) {
      const auto renewed =
          executor.RenewControlLease(lease.value().id, "robotsh");
      if (!renewed.ok()) {
        std::cerr << "renew lease: " << renewed.status() << '\n';
        return false;
      }
      renew_at = renewed.value().expires_at - half_ttl;
    }
    return true;
  };
  auto submit = [&](robot::CommandType type, robot::CommandPayload body,
                    const char* key) {
    robot::CommandRequest request;
    request.type = type;
    request.payload = std::move(body);
    request.client_id = "robotsh";
    request.lease_id = lease.value().id;
    request.idempotency_key = key;
    return executor.Submit(std::move(request));
  };

  bool ok = true;
  const auto acquire =
      submit(robot::CommandType::kAcquireControl, std::monostate{}, "acquire");
  if (!acquire.ok()) {
    std::cerr << "submit acquire: " << acquire.status() << '\n';
    ok = false;
  } else if (WaitDone(executor, acquire.value(), wait_next_poll) &&
             WaitSnapshot(executor,
                          [](const robot::RobotSnapshot& snapshot) {
                            return snapshot.api_control;
                          },
                          "API control", wait_next_poll)) {
    const auto power =
        submit(robot::CommandType::kPowerOn, std::monostate{}, "power-on");
    if (!power.ok()) {
      std::cerr << "submit power-on: " << power.status() << '\n';
      ok = false;
    } else if (WaitDone(executor, power.value(), wait_next_poll) &&
               WaitSnapshot(executor,
                            [](const robot::RobotSnapshot& snapshot) {
                              return snapshot.lifecycle ==
                                     robot::RobotLifecycleState::kReady;
                            },
                            "servo-on (READY state)", wait_next_poll)) {
      const auto move = submit(robot::CommandType::kMoveJ, payload, "movej");
      if (!move.ok()) {
        std::cerr << "submit movej: " << move.status() << '\n';
        ok = false;
      } else {
        ok = WaitDone(executor, move.value(), wait_next_poll);
      }
    } else {
      ok = false;
    }
  } else {
    ok = false;
  }
  executor.Shutdown();
  return ok ? 0 : 1;
}

}  // namespace

int main(int argc, char* argv[]) {
  if (argc == 2 && std::string(argv[1]) == "version") {
    PrintVersion();
    return 0;
  }
  if (argc == 3 && std::string(argv[1]) == "state") {
    std::signal(SIGINT, HandleSignal);
    std::signal(SIGTERM, HandleSignal);
    return PrintState(argv[2]);
  }
  if ((argc == 9 || argc == 10) && std::string(argv[1]) == "movej") {
    std::signal(SIGINT, HandleSignal);
    std::signal(SIGTERM, HandleSignal);
    return RunMoveJ(argv[2], argc, argv);
  }
  PrintUsage(argv[0]);
  return 2;
}
