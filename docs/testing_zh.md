# ER7-900 真机测试指南

本指南使用同一台 Linux 主机上的两个终端。**终端 A** 运行 `robot-manager` 并独占控制柜连接，**终端 B** 运行 `robot-node-test` 并加载发布包里的真实节点。两个终端都从仓库根目录开始。第 3～5 节的节点命令输入终端 B 的测试控制台，每次一条。

## 1. 构建并确认只读连接

在 x86-64 Linux 上准备 EFORT SDK（`3rdparty/efort_sdk`）、rapidyaml 单头文件（`3rdparty/rapidyaml/include/ryml_all.hpp`）及编译依赖。下面的 CTest 是上机前的离线自检，预期 7/7 通过。[Linux 构建说明](../README.md#linux-build)

```bash
cmake --preset linux-efort-release
cmake --build --preset linux-efort-release -j4
ctest --preset linux-efort-release --output-on-failure
mkdir -p build/er7-hil
cp -n config/robots/er7_900.yaml build/er7-hil/robot.yaml
vi build/er7-hil/robot.yaml
```

核对 `robot.id` 为 `er7-900-01`、`robot.model` 为 `ER7-900`、`robot.driver` 为 `efort`，并核实 `robot.address`（ETH3B 出厂值 `192.168.1.12`）。首次读取时设 `limits.motion_enabled` 为 `false`。机械臂停稳并在示教器下电后，确认原服务已断开，在终端 A 读取状态。

```bash
./build/linux-efort-release/robotsh state build/er7-hil/robot.yaml
```

型号与铭牌一致、输出含 `connected=1 servo=0 moving=0 alarm=0` 并与示教器一致，即通过。`robotsh state` 读取后会断开。初始已有报警时先登记报警并按现场流程处置。[上电前读取报警和复位的方法](er7_rpc_testing_zh.md)

## 2. 准备工位，启动服务

由示教员在 T1 模式记录以下数据。运动只用当前工位示教并验证过的点。先约定到位误差，验证整段路径、回程和停止余量，记下每次试验的起始姿态。

| 要测的功能                | 上机前填写或核对                                                                                                                                                         |
| ------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| MoveJ、Hold、Resume、Stop | 起点 A、相邻点 B 的 J1～J6 **绝对角度**，以及一段能观察到运动、可在中途停下的低速路径。                                                                            |
| MoveL、MoveC              | 工具名、工件名和同一工件系下示教的 XYZ（mm）、ABC（°）。MoveL 需直线终点，MoveC 需圆弧途经点和终点，实际起点、途经点、终点的 XYZ 不共线。选择适用零构型、零圈数的路线。 |
| 数字 I/O、程序            | 从接线表取得可切换的 DI 和可写的测试 DO，记录 DO 原值及端子。记录控制柜上已审定的测试程序完整文件名和预期结束状态。                                                      |

在终端 A 打开测试配置，核对已预填的关节范围，并填写本次测试所需的工位参数。

```bash
vi build/er7-hil/robot.yaml
```

- `limits.joint_limits_deg` 已按表 2-2 预填 J1～J6 的六组 `"min:max"`（度）。逐轴与控制柜软限位和工位核准范围比对，把较窄的边界写入配置。关节和线速度上限也核准后，再设置 `motion_enabled: true`。[ER7-900 机械手册 V1.8.4，第 11–12 页](<../3rdparty/efort_sdk/docs/ER7-900/ER7-900 工业机器人机械使用维护手册 V1.8.4.pdf#page=16>)
- `limits.cartesian_workspace` 填工件名 `frame` 以及该工件系中经核准的 TCP 范围 `x_mm/y_mm/z_mm`。使用 `wobj0` 示教时，配置和命令的 `work_object` 均填 `wobj0`。手册给出的 911 mm 是最大活动半径，三个方向的边界取决于实际安装、工具和工装。[机械手册图 2-5，第 13 页](<../3rdparty/efort_sdk/docs/ER7-900/ER7-900 工业机器人机械使用维护手册 V1.8.4.pdf#page=18>)
- `limits.writable_digital_outputs` 仅填本次核准的 DO。测程序时再启用 `limits.program_execution_enabled: true`，在 `limits.approved_programs` 写入同一个程序文件名。

将机械臂停在已记录的起点，核对工具、负载、低速全局倍率和自动模式。确认安全门、急停和停止余量，清空运动区，观察员在围栏外可触及硬件急停。危险时使用硬件急停。配置在服务启动时加载。

**终端 A** 启动服务，保持前台运行。

```bash
./build/linux-efort-release/robot-manager --config build/er7-hil/robot.yaml
```

**终端 B** 先经 gRPC 核对同一台设备，再启动节点测试工具。

```bash
./build/linux-efort-release/robotctl state 127.0.0.1:50051 er7-900-01
./build/linux-efort-release/robot-node-test 127.0.0.1:50051 er7-900-01 \
  build/linux-efort-release/nodes/robot --move-timeout-ms 120000
```

本例给每次运动最多 120 秒，省略 `--move-timeout-ms 120000` 时默认为 30 秒。控制台为 `open` 和本次启动的所有节点统一设置 `grpc.move_timeout_ms`，申请 API 控制权、伺服上电准备和运行程序也使用这个时限。提交运动时，剩余时间会写入服务端命令的执行期限，超时将触发停止。控制台里的 `move_l` 命令照常填写 `target`、`profile` 等节点参数。

确认型号正确、机械臂静止后，在终端 B 的节点控制台输入以下命令。它会取得租约、申请 API 控制权并请求**伺服上电**。

```text
open
```

看到 `OK open` 后开始测试。第 3～5 节每个输入框**一行一条命令，逐行回车**。带 JSON 的命令回车即提交。只输入节点名则进入交互填写模式，运动、写 DO 和运行程序会回显参数并提示输入 `send`。

下列点位、速度、通道和程序名都是示例值。上机前用示教器、接线表和程序白名单确认现场值，直接填写在相应命令中。每个运动用例均从实机当前位姿出发，开始前单独核对起点。

## 3. 状态、速度和报警

### 01　`read_state` 读取一次状态

**前置条件**　控制台已显示 `OK open`，机械臂静止。

**测试输入**

```text
read_state {"samples":1}
```

**预期输出**　`OK read_state` 后跟一帧 JSON，含 `"connected":true`、`"servo_on":true` 和 `"moving":false`。

**通过条件**　将 `joints` 的六个绝对角与示教器逐轴对照。`pose` 的六个数对应**基坐标系**下的 TCP 位姿。

### 02　`set_speed` 设置全局倍率

**前置条件**　工位已核准示例中的 10% 全局倍率。

**测试输入**

```text
set_speed {"ratio":10}
```

**预期输出**　`OK set_speed {}`。

**通过条件**　示教器上的全局倍率更新为 10%。

### 03　`read_alarms` 读取当前报警

**前置条件**　已在示教器打开当前报警列表。

**测试输入**

```text
read_alarms {}
```

**预期输出**　健康工位返回 `OK read_alarms []`，有报警时列表包含报警详情。EFORT 读取详情需要下载控制柜日志。默认最多等待 30 秒，按第 2 节示例启动时为 120 秒，Graph 设置的更早截止时间仍然生效。

**通过条件**　返回的报警码和消息与示教器上的当前报警一致。

### 04　`clear_fault` 复位普通报警

**前置条件**　已打开的会话中出现可复位的普通报警。机械臂已停稳，已记录报警码并排除原因。

**测试输入**

```text
clear_fault {}
read_alarms {}
```

**预期输出**　先返回 `OK clear_fault {}`，再返回更新后的报警列表。

**通过条件**　原报警码从返回列表和示教器上消失。无普通报警时可验证调用成功，将实际复位记为“未测”。

## 4. 运动、暂停和停止

控制台把命令交给后台任务后会显示 `STARTED`。用 `wait` 查看服务端的执行结果，实际运动状态可通过示教器或 `read_state` 核对。每次输入 `wait` 最多等 1 秒，若显示 `PENDING`，继续观察后可再输入一次。重复查询时，原运动的总时限仍从提交时算起。看到本用例的终态后再执行下一步。命令超时或方向异常时，先按现场流程停稳并核实实际位置。

### 05　`move_j` 移动到指定关节角

**前置条件**　服务已加载第 2 节核准的六轴软限位并启用运动。`move_j.target` 填示教器的 J1～J6 绝对角度（°），对应 `read_state.joints`。单独的 `pose` 字段是 TCP 位姿，前三项单位为毫米。在示教器核对本例起点为 `[9,-15,25,0,40,5]` ° 后，本例只将 J1 增加 1°，关节速度为 5%。

**测试输入**

```text
move_j {"tool":"tool0","work_object":"wobj0","target":[10,-15,25,0,40,5],"profile":{"speed_percent":5,"blend":0}}
wait
```

看到运动成功后读取状态。

```text
read_state {"samples":1}
```

**预期输出**　依次看到 `STARTED move_j`、`OK move_j {}`，状态中 `"moving":false`。

**通过条件**　实际停稳，示教器上的六个关节角分别与 `[10,-15,25,0,40,5]` ° 在约定误差内。

### 06　`move_l` 末端沿工件 X 轴移动 5 mm

**前置条件**　在 `tool0 / wobj0` 下示教并验证下表的直线，机械臂停在起点。XYZ 单位为 mm，ABC 单位为度，表内均为工件系下的绝对 TCP 位姿。

| 点位 |   X | Y |   Z |   A | B |   C |
| ---- | --: | -: | --: | --: | -: | --: |
| 起点 | 445 | 0 | 550 | 180 | 0 | 180 |
| 终点 | 450 | 0 | 550 | 180 | 0 | 180 |

**测试输入**

```text
move_l {"tool":"tool0","work_object":"wobj0","target":[450,0,550,180,0,180],"profile":{"speed_mm_per_second":5,"blend_mm":0}}
wait
```

到位后读取状态。

```text
read_state {"samples":1}
```

**预期输出**　依次看到 `STARTED move_l`、`OK move_l {}`，状态中 `"moving":false`。

**通过条件**　TCP 以 5 mm/s 的指令线速度沿工件 X 正向直线运动，姿态保持不变。用示教器在 `tool0 / wobj0` 下核对终点 `[450,0,550,180,0,180]`。例如位置容差为 0.5 mm、实测 XYZ 为 `[449.8,0.1,550.2]` 时，空间位置误差为 **0.30 mm**，位置项通过。姿态按现场约定的角度误差单独核对。

### 07　`move_c` 经过途经点到达圆弧终点

**前置条件**　本例接在用例 06 后。示教器中 `tool0 / wobj0` 的实际起点为 `[450,0,550,180,0,180]`，整段圆弧及其间隙已验证。

**测试输入**

```text
move_c {"tool":"tool0","work_object":"wobj0","via":[455,5,550,180,0,180],"target":[460,0,550,180,0,180],"profile":{"speed_mm_per_second":10,"blend_mm":0}}
wait
```

到位后读取状态。

```text
read_state {"samples":1}
```

**预期输出**　依次看到 `STARTED move_c`、`OK move_c {}`，状态中 `"moving":false`。

**通过条件**　TCP 在工件 XY 平面沿 Y 正向一侧走半圆，经过 `[455,5,550]`，停在 `[460,0,550]`。在示教器同一工件系核对终点及姿态 `[180,0,180]`。

### 08　`hold` 在运动中暂停

**前置条件**　重新核准并回到用例 06 的直线起点。路径须留出足够的观察和停机时间。

**测试输入**

启动本轮运动。

```text
move_l {"tool":"tool0","work_object":"wobj0","target":[450,0,550,180,0,180],"profile":{"speed_mm_per_second":5,"blend_mm":0}}
```

观察到机械臂实际移动后发出暂停。看到暂停成功且机械臂停稳后，再输入第二行。

```text
hold {}
read_state {"samples":1}
```

**预期输出**　启动后显示 `STARTED move_l`。暂停命令返回 `OK hold {}`，停稳后快照中 `"moving":false`。

**通过条件**　机械臂停在起点和终点之间。保留当前会话及这条运动，接着执行用例 09。

### 09　`resume` 恢复原运动

**前置条件**　用例 08 的 MoveL 处于暂停状态，余程已核准。暂停时间计入原运动的 30 秒预算。

**测试输入**

```text
resume {}
wait
```

原运动成功结束后读取状态。

```text
read_state {"samples":1}
```

**预期输出**　先看到 `OK resume {}`，再看到原命令的 `OK move_l {}`。

**通过条件**　机械臂从暂停点继续沿原直线运动，到达 `[450,0,550,180,0,180]` 并停稳。整个恢复过程只提交了一次 MoveL。

### 10　`stop` 在运动中受控停止

**前置条件**　单独开始一轮试验，核准并回到用例 06 的起点。

**测试输入**

启动运动。

```text
move_l {"tool":"tool0","work_object":"wobj0","target":[450,0,550,180,0,180],"profile":{"speed_mm_per_second":5,"blend_mm":0}}
```

观察到实际移动后发出受控停止，再查询原运动结果。

```text
stop {"mode":0}
wait
```

停稳后读两次状态，两次输入至少间隔一个状态采样周期（默认 50 ms）。

```text
read_state {"samples":1}
read_state {"samples":1}
```

**预期输出**　Stop 返回 `OK stop {}`，原运动报告 `CANCELLED move_l`，后续两次快照均为 `"moving":false`。

**通过条件**　机械臂停在途中且未自行恢复。若原命令先返回 `OK move_l {}` 并到达终点，记录“未验证中途停止”。记录实际停点并重新核准后续路径。

## 5. 数字 I/O 和控制器程序

以下用例假设 DI7 接测试开关，DO7 接可安全切换的指示灯，DO7 原值为 `false`。DI7 和 DO7 各自独立。

### 11　`io_read` 读取数字输入

**前置条件**　已按接线表核对服务通道 7 对应的测试开关。

**测试输入**

将开关置低，然后读取。

```text
io_read {"kind":"di","channel":7}
```

将同一开关置高，再次读取。

```text
io_read {"kind":"di","channel":7}
```

**预期输出**　两次分别返回 `OK io_read false`、`OK io_read true`。

**通过条件**　两个电平与示教器的 DI7 和开关实际状态一致，测完恢复开关原状。

### 12　`io_write` 写入并恢复数字输出

**前置条件**　测试 DO 已加入输出白名单。以下输入按 DO7 原值为 `false` 编写。

**测试输入**

先读取并记录原值。

```text
io_read {"kind":"do","channel":7}
```

确认原值为低后置高，并读回。

```text
io_write {"channel":7,"value":true}
io_read {"kind":"do","channel":7}
```

观察到灯亮后恢复原值，并再次读回。

```text
io_write {"channel":7,"value":false}
io_read {"kind":"do","channel":7}
```

**预期输出**　两次写入均返回 `OK io_write {}`。三次读回的值依次为 `false`、`true`、`false`。

**通过条件**　端子和指示灯同步变化，结束后恢复原状。若现场原值为高，应先写低再恢复高。

### 13　`wait_di` 等待数字输入达到目标

**前置条件**　DI7 已置低，可由现场人员切换。

**测试输入**

启动等待。

```text
wait_di {"channel":7,"value":true,"timeout_ms":5000}
```

在 5 秒内将 DI7 置高，然后查询结果。

```text
wait
```

测试超时分支时，将 DI7 重新置低。重复以下输入，保持低电平至到期后再执行最后一行。

```text
wait_di {"channel":7,"value":true,"timeout_ms":5000}
wait
```

**预期输出**　两次启动均显示 `STARTED wait_di`。匹配时返回 `OK wait_di {}`，超时用例返回 `ERROR wait_di`。

**通过条件**　第一次在实际电平匹配后完成，第二次保持低电平直到超时。恢复输入原状。本次会话含预期超时，工具退出码为 1。

### 14　`run_program` 运行白名单程序

**前置条件**　示例程序 `approved-program.xpl` 已存在于控制柜并已获准运行。已核对程序起点、影响的设备、预期终态和停止方式。程序能在 30 秒预算内结束。

**测试输入**

提交后观察示教器上的程序名和执行过程，再查询结果。

```text
run_program {"name":"approved-program.xpl"}
wait
```

**预期输出**　先看到 `STARTED run_program`，程序结束后看到 `OK run_program {}`。

**通过条件**　实际运行的文件名正确，控制器程序达到预期终态，机械臂已停稳。

## 6. 下电、复查和记录

确认机械臂和控制器程序已停止，恢复本次更改的 I/O。若仍在运动且通信可用，先按用例 10 发出受控停止。通信中断时按现场停机流程处置。

**终端 B**　结束控制会话。

```text
quit
```

看到 `OK quit` 后，在示教器下电。**终端 A** 按 Ctrl+C 结束本次启动的服务。在测试配置中将 `motion_enabled` 和 `program_execution_enabled` 恢复为 `false`，撤销临时放行的 DO，再复查状态。

```bash
vi build/er7-hil/robot.yaml
./build/linux-efort-release/robotsh state build/er7-hil/robot.yaml
```

预期状态含 `connected=1 servo=0 moving=0 alarm=0`。记录服务版本、工位、用例编号、现场输入、实测值和结论（通过／失败／未测）。租约、状态订阅、独立上下电、Jog 及程序中止另见[真机 gRPC 功能测试](er7_rpc_testing_zh.md)。
