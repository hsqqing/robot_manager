// 在命令进入驱动前执行租约、状态、速度和工作空间等安全检查。
#ifndef ROBOT_CONTROL_COMMAND_GUARD_H_
#define ROBOT_CONTROL_COMMAND_GUARD_H_

#include "robot/types/command.h"
#include "robot/types/status.h"
#include "robot/types/types.h"

namespace robot {

class CommandGuard {
 public:
  explicit CommandGuard(SafetyPolicy policy);

  Status Validate(const CommandRequest& request, const RobotSnapshot& snapshot,
                  bool lease_valid, bool jog_active) const;

  // 支持命令行工具在上电前校验关节目标和运动参数，执行时仍须检查实时状态。
  Status ValidateMoveJ(const MoveJPayload& payload) const;

 private:
  Status ValidateMoveL(const MoveLPayload& payload) const;
  Status ValidateMoveC(const MoveCPayload& payload) const;
  Status ValidateCommonMotion(
      const RobotSnapshot& snapshot, bool lease_valid,
      RobotLifecycleState required_state = RobotLifecycleState::kReady) const;

  SafetyPolicy policy_;
};

}  // namespace robot

#endif  // ROBOT_CONTROL_COMMAND_GUARD_H_
