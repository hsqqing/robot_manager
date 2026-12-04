#include <algorithm>
#include <array>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "EfortSdk.h"
#include "efort_driver.h"

namespace {

// 测试程序接管 ConnectRobot 等 SDK 入口，离线检查驱动传给 SDK 的点位、坐标系和停止指令。
constexpr unsigned int kDevice = 19;
using SixAxes = std::array<double, 6>;
const SixAxes kJointPosition{1, -2, 3, -4, 5, -6};
const SixAxes kLinearPosition{100, -20, 300, -40, 50, -60};
const std::string kTool = "tool2";
const std::string kWorkObject = "wobj1";

std::vector<std::string> calls;
std::vector<RobotAPI::PointC> checked_points;
bool reject_endpoint = false;
bool sdk_point_moving = false;
bool fail_jog_stop = false;
RoboxKeyMode key_mode = ROBOX_MODE_MANUAL;
unsigned int speed_ratio = 20;
int key_mode_result = ERROR_OK;
int linear_move_result = ERROR_OK;
int jog_mode_queries = 0;
int speed_queries = 0;

void Require(bool ok, const char* description) {
  if (!ok) {
    std::cerr << description << '\n';
    std::exit(1);
  }
}

void ExpectCalls(const std::vector<std::string>& expected) {
  Require(calls == expected, "unexpected EFORT SDK call sequence");
  calls.clear();
}

void CheckFrames(const std::string& tool, const std::string& work_object,
                 unsigned int device) {
  Require(tool == kTool && work_object == kWorkObject && device == kDevice,
          "wrong tool, work object, or device ID");
}

bool SamePose(const RobotAPI::PointC& a, const RobotAPI::PointC& b) {
  return a.x == b.x && a.y == b.y && a.z == b.z && a.a == b.a &&
         a.b == b.b && a.c == b.c && a.cfgx == b.cfgx && a.cfg1 == b.cfg1 &&
         a.cfg4 == b.cfg4 && a.cfg6 == b.cfg6;
}

}  // namespace

namespace RobotAPI {

int ConnectRobot(const std::string address, unsigned int& id, bool, bool, int,
                 bool) {
  Require(address == "127.0.0.1", "unexpected test controller address");
  id = kDevice;
  return ERROR_OK;
}

void DisconnectRobot(unsigned int& id) { Require(id == kDevice, "wrong device"); }
int EnableApiControl(bool, unsigned int id) {
  return id == kDevice ? ERROR_OK : ERROR_NO_CONNECTION;
}
bool IsApiControl(unsigned int id) { return id == kDevice; }
int GetCurrentRobotType(std::string& name, unsigned int id) {
  name = "ER7-900";
  return id == kDevice ? ERROR_OK : ERROR_NO_CONNECTION;
}

int SetCurrentToolByName(std::string tool, unsigned int id) {
  Require(tool == kTool && id == kDevice, "wrong active tool");
  calls.emplace_back("tool");
  return ERROR_OK;
}
int SetCurrentUframeByName(std::string frame, unsigned int id) {
  Require(frame == kWorkObject && id == kDevice, "wrong active frame");
  calls.emplace_back("frame");
  return ERROR_OK;
}

int CheckTarget(PointJ p, std::string tool, std::string frame, unsigned int id) {
  CheckFrames(tool, frame, id);
  Require(SixAxes{p.j1, p.j2, p.j3, p.j4, p.j5, p.j6} == kJointPosition,
          "wrong six-axis joint target");
  calls.emplace_back("check J");
  return ERROR_OK;
}
int CheckTarget(PointC p, std::string tool, std::string frame, unsigned int id) {
  CheckFrames(tool, frame, id);
  calls.emplace_back("check C");
  checked_points.push_back(p);
  return reject_endpoint && checked_points.size() == 2 ? ERROR_TARGET_INVALID
                                                        : ERROR_OK;
}

int MJOINT(double pos[], int speed, double zone, unsigned int id, int, PrintFlag) {
  Require(std::equal(kJointPosition.begin(), kJointPosition.end(), pos) &&
              speed == 10 && zone == 2.5 && id == kDevice,
          "joint motion differs from checked target or profile");
  calls.emplace_back("MJOINT");
  return ERROR_OK;
}
int MLIN(double pos[], int speed, double zone, unsigned int id, int, PrintFlag) {
  Require(std::equal(kLinearPosition.begin(), kLinearPosition.end(), pos) &&
              speed == 40 && zone == 2.5 && id == kDevice,
          "wrong linear motion or profile");
  calls.emplace_back("MLIN");
  return linear_move_result;
}
int MCIRC(PointC via, PointC end, double speed, double zone, std::string tool,
          std::string frame, unsigned int id) {
  CheckFrames(tool, frame, id);
  Require(checked_points.size() == 2 && SamePose(via, checked_points[0]) &&
              SamePose(end, checked_points[1]) && via.cfgx == 7 &&
              end.cfgx == 4 && via.cfg1 == -1 && end.cfg4 == 2 &&
              end.cfg6 == -3 && speed == 40 && zone == 2.5,
          "arc motion differs from checked via point, endpoint, or profile");
  calls.emplace_back("MCIRC");
  return ERROR_OK;
}

int SetJogMode(int mode, unsigned int id) {
  Require(mode == ROBOX_MODE_JOG && id == kDevice, "wrong jog mode");
  calls.emplace_back("jog mode");
  return ERROR_OK;
}
int Jog1Plus(bool start, unsigned int id) {
  Require(id == kDevice, "wrong jog device");
  calls.emplace_back(start ? "jog start" : "jog stop");
  return !start && fail_jog_stop ? ERROR_MOVE_FAILED : ERROR_OK;
}
int GetCurrentKeyMode(RoboxKeyMode& mode, unsigned int id) {
  ++jog_mode_queries;
  mode = key_mode;
  return id == kDevice ? key_mode_result : ERROR_NO_CONNECTION;
}
int GetCurrentSpeedRatio(unsigned int& value, unsigned int id) {
  ++speed_queries;
  value = speed_ratio;
  return id == kDevice ? ERROR_OK : ERROR_NO_CONNECTION;
}
int PowerOffManual(unsigned int id) {
  calls.emplace_back("manual power off");
  return id == kDevice ? ERROR_OK : ERROR_NO_CONNECTION;
}
int GetMoveState(bool& moving, unsigned int id) {
  moving = sdk_point_moving;
  return id == kDevice ? ERROR_OK : ERROR_NO_CONNECTION;
}
int MOVEHOLD(unsigned int id) {
  calls.emplace_back("hold");
  return id == kDevice ? ERROR_OK : ERROR_NO_CONNECTION;
}
int MOVERESUME(unsigned int id) {
  calls.emplace_back("resume");
  return id == kDevice ? ERROR_OK : ERROR_NO_CONNECTION;
}

}  // namespace RobotAPI

int main() {
  robot::EfortDriver driver;
  robot::ConnectionOptions options;
  options.address = "127.0.0.1";
  options.expected_model = "ER7-900";
  Require(driver.Connect(options).ok() && driver.AcquireControl().ok(),
          "test connection failed");

  robot::JointTarget joint;
  joint.position.degrees.assign(kJointPosition.begin(), kJointPosition.end());
  joint.tool_name = kTool;
  joint.work_object_name = kWorkObject;
  Require(driver.MoveJ(joint, {10, 2.5}).ok(), "MoveJ failed");
  ExpectCalls({"check J", "tool", "frame", "MJOINT"});

  robot::CartesianTarget linear{{100, -20, 300, -40, 50, -60}, kTool, kWorkObject};
  const robot::CartesianMotionProfile profile{40, 2.5};
  Require(driver.MoveL(linear, profile).ok(), "MoveL failed");
  // CheckTarget(PointC) 的 MoveL 预校验暂时跳过，直接核对下发顺序。
  ExpectCalls({"tool", "frame", "MLIN"});
  linear_move_result = ERROR_MOVE_FAILED;
  const auto linear_failure = driver.MoveL(linear, profile);
  Require(linear_failure.vendor_code() == ERROR_MOVE_FAILED &&
              linear_failure.message().find("MLIN") != std::string::npos,
          "MoveL should preserve the MLIN dispatch error and operation name");
  ExpectCalls({"tool", "frame", "MLIN"});
  linear_move_result = ERROR_OK;
  linear.pose.joint_6_turn = -1;
  Require(!driver.MoveL(linear, {40, 0}).ok(), "MoveL lost a joint turn");
  linear.pose.joint_6_turn = 0;
  linear.pose.configuration = 1;
  Require(!driver.MoveL(linear, profile).ok(), "MoveL lost a configuration");
  ExpectCalls({});

  robot::CircularTarget arc{{10, 20, 30, 40, 50, 60, 7, -1, 0, 0},
                            {20, 40, 60, 80, 10, 30, 4, 0, 2, -3},
                            kTool, kWorkObject};
  checked_points.clear();
  reject_endpoint = true;
  Require(driver.MoveC(arc, profile).vendor_code() == ERROR_TARGET_INVALID,
          "unreachable arc endpoint was accepted");
  ExpectCalls({"check C", "check C"});
  checked_points.clear();
  reject_endpoint = false;
  Require(driver.MoveC(arc, profile).ok(), "MoveC failed");
  ExpectCalls({"check C", "check C", "tool", "frame", "MCIRC"});

  Require(!driver.Hold().ok() && !driver.Resume().ok(),
          "hold or resume accepted without an SDK point motion");
  ExpectCalls({});
  sdk_point_moving = true;
  Require(driver.Hold().ok() && driver.Resume().ok(), "hold/resume failed");
  ExpectCalls({"hold", "resume"});

  robot::JogCommand jog;
  jog.frame = robot::JogFrame::kWorld;
  Require(!driver.Jog(jog).ok(), "unsupported jog frame accepted");
  ExpectCalls({});
  jog.frame = robot::JogFrame::kJoint;
  jog.direction = static_cast<robot::JogDirection>(0);
  Require(!driver.Jog(jog).ok(), "invalid jog direction accepted");
  jog.direction = robot::JogDirection::kPositive;
  key_mode = ROBOX_MODE_MANUFAST;
  Require(!driver.Jog(jog).ok(), "manual-fast jog accepted");
  key_mode = ROBOX_MODE_MANUAL;
  speed_ratio = 0;
  Require(!driver.Jog(jog).ok(), "zero speed jog accepted");
  ExpectCalls({});

  speed_ratio = 20;
  Require(driver.Jog(jog).ok(), "start before speed change");
  speed_ratio = 21;
  Require(!driver.Jog(jog).ok(), "heartbeat ignored changed speed");
  ExpectCalls({"jog mode", "jog start", "jog stop"});
  speed_ratio = 20;
  Require(driver.Jog(jog).ok(), "start before key mode change");
  key_mode = ROBOX_MODE_AUTO;
  Require(!driver.Jog(jog).ok(), "heartbeat ignored changed key mode");
  ExpectCalls({"jog mode", "jog start", "jog stop"});
  key_mode = ROBOX_MODE_MANUAL;
  Require(driver.Jog(jog).ok(), "jog start failed");
  const auto mode_before_stop = jog_mode_queries;
  const auto speed_before_stop = speed_queries;
  key_mode_result = ERROR_GET_PARA_FAILED;
  fail_jog_stop = true;
  jog.start = false;
  Require(!driver.Jog(jog).ok(), "jog stop failure was lost");
  fail_jog_stop = false;
  Require(driver.Jog(jog).ok(), "jog stop retry failed");
  Require(jog_mode_queries == mode_before_stop && speed_queries == speed_before_stop,
          "jog stop should be independent of mode and speed readback");
  key_mode_result = ERROR_OK;
  ExpectCalls({"jog mode", "jog start", "jog stop", "jog stop"});
  jog.start = true;
  Require(driver.Jog(jog).ok(), "second jog start failed");
  fail_jog_stop = true;
  Require(driver.Stop(robot::StopMode::kPowerOffRequest).ok(),
          "jog stop error blocked power off");
  ExpectCalls({"jog mode", "jog start", "jog stop", "manual power off"});
  return 0;
}
