# ER7-900 真机 gRPC 验收

在连接控制柜的 Linux 计算机上操作。终端 A 运行一个 `robot-manager`，终端 B 使用 Python。两个终端均从仓库根目录开始。先完成只读测试，再选测自动模式上电、程序或 T1 点动。每轮写操作结束都执行最后一节。运动、I/O 等 Graph 节点的操作见[真机测试指南](testing_zh.md)。

## 1. 启动服务并生成客户端

终端 A 准备测试副本。首次运行核对控制柜实际 IP、`driver: efort`、`model: ER7-900`、`axis_count: 6`、`motion_enabled: false`、`program_execution_enabled: false`。确认示教器显示静止、伺服已下电，现场其他控制应用已退出。若已有管理该控制柜的同配置服务，使用已有服务。构建依赖见 [Linux 构建说明](../README.md#linux-build)。

```bash
cmake --preset linux-efort-release
cmake --build --preset linux-efort-release -j4
mkdir -p build/er7-hil
cp -n config/robots/er7_900.yaml build/er7-hil/robot.yaml
vi build/er7-hil/robot.yaml
./build/linux-efort-release/robot-manager --config build/er7-hil/robot.yaml
```

终端 B 使用带 `venv` 和 `pip` 的 Python 3（Ubuntu/Debian 对应 `python3-venv`）。首次安装客户端并生成绑定。此后可直接执行最后一行打开交互终端。

```bash
python3 -m venv build/er7-hil/venv
build/er7-hil/venv/bin/python -m pip install grpcio grpcio-tools protobuf
mkdir -p build/er7-hil/python
build/er7-hil/venv/bin/python -m grpc_tools.protoc -I api/proto \
  --python_out=build/er7-hil/python --grpc_python_out=build/er7-hil/python \
  api/proto/robot/v1/common.proto api/proto/robot/v1/lease.proto api/proto/robot/v1/robot.proto
build/er7-hil/venv/bin/python -q
```

下面的 Python 块在同一个交互终端执行。含 `input(...)` 的行请单独执行，在提示符输入现场值后再继续。先加载接口和查询函数。

```python
import sys, threading, time, uuid
from types import SimpleNamespace
sys.path[:0] = ["build/er7-hil/python", "tools"]
import grpc
from robot.v1 import lease_pb2 as ll, robot_pb2 as pb
from robot.v1.robot_pb2_grpc import RobotControlServiceStub
from robot_debug_client import renew_loop, wait_command

channel = grpc.insecure_channel("127.0.0.1:50051")
stub = RobotControlServiceStub(channel)
robot_id, client = "er7-900-01", "hil-operator"
query = pb.GetStateRequest(robot_id=robot_id)

def state():
    return stub.GetState(query, timeout=3, wait_for_ready=True)

def observe(check, seconds=5):
    seq = state().sequence
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        s = state()
        if s.sequence > seq and s.connected and not s.state_stale and check(s):
            return s
        time.sleep(0.05)
    raise RuntimeError("未读到预期的新鲜状态，请核对示教器")

def done(ticket, expected=pb.COMMAND_STATE_SUCCEEDED):
    print("command_id", ticket.command_id)
    record = wait_command(stub, robot_id, ticket.command_id, 35)
    if record.state != expected:
        raise RuntimeError(pb.CommandState.Name(record.state))
    return record

```

## 2. 只读状态、状态流和报警

```python
print(state())
print(stub.ReadAlarms(query, timeout=3))
stream = stub.StreamState(pb.StreamStateRequest(robot_id=robot_id, maximum_rate_hz=5), timeout=4)
try:
    for _ in range(3):
        s = next(stream)
        print(s.sequence, s.connected, s.state_stale, s.moving, list(s.joints.degrees))
finally:
    stream.cancel()

```

核对机型、六轴角度和报警明细与示教器一致。三次采样应看到序号推进、`connected=True`、`state_stale=False`。只做通信测试到此即可执行 `channel.close()` 并退出客户端。

## 3. 获取、查询、续租，验证命令幂等

上电测试可保持运动策略关闭。若本轮选测程序或点动，先在终端 A 停止服务，填好六组现场软限位、启用 `motion_enabled` 后重启。测程序时另设 `program_execution_enabled: true` 并在 `approved_programs` 中填入现场审核通过的测试程序。所有改动在服务启动时生效。重做第 2 节核对状态，确认控制柜由本次试验独占。

```python
def acquire():
    lease = stub.AcquireControlLease(ll.AcquireControlLeaseRequest(robot_id=robot_id, client_id=client), timeout=3)
    fields = dict(robot_id=robot_id, client_id=client, lease_id=lease.lease_id)
    queried = stub.QueryLease(ll.QueryLeaseRequest(**fields), timeout=2)
    renewed = stub.RenewControlLease(ll.RenewControlLeaseRequest(**fields), timeout=2)
    assert queried.expires_at == lease.expires_at and renewed.expires_at.ToNanoseconds() > queried.expires_at.ToNanoseconds()
    print("lease_id", lease.lease_id, "expires_in_ms", renewed.expires_in_ms)
    cancel = threading.Event()
    args = SimpleNamespace(robot_id=robot_id, client_id=client, lease_ttl_ms=renewed.expires_in_ms)
    thread = threading.Thread(target=renew_loop, args=(stub, args, lease.lease_id, cancel), daemon=True)
    thread.start()
    return fields, cancel, thread

fields, cancel, thread = acquire()

def context(budget=30000):
    if cancel.is_set():
        raise RuntimeError("续租中断，请转现场收尾")
    return pb.CommandContext(**fields, idempotency_key=uuid.uuid4().hex, timeout_ms=budget)

request = context()
first = stub.AcquireApiControl(request, timeout=3)
retry = stub.AcquireApiControl(request, timeout=3)
assert first.command_id == retry.command_id
done(first)
print(observe(lambda s: s.api_control).api_control)
```

通过条件为查询保持原到期时间，续租延后到期时间，同一请求返回同一命令编号。`done` 调用 `GetCommand`，打印终态、结果码和厂商码，预期 `SUCCEEDED`、`code=0`，新状态的 `api_control=True`。看到续租失败、通信中断或状态异常时停止新动作，现场确认停止并下电。危险时使用硬件急停。

如果上电前已有普通报警，用第 2 节的 `ReadAlarms` 对照示教器，确认原因已排除、急停已释放后，单独执行 `done(stub.ClearFault(context(), timeout=3))`。再用 `print(stub.ReadAlarms(query, timeout=3))` 和示教器核对原报警已消失。

## 4. 自动模式上电和程序（选测）

先在示教器核对已停稳、自动模式、无报警或急停，安全门和急停可用，人员在运动区外。输入本轮现场核准的低速倍率，核对设置后的读数。

```python
ratio = int(input("输入现场批准的低速全局倍率（整数百分比）："))
done(stub.SetSpeed(pb.SetSpeedRequest(context=context(), ratio=ratio), timeout=3))
print(observe(lambda s: s.speed_ratio == ratio).speed_ratio)
```

确认上电条件满足后单独执行。

```python
done(stub.PowerOn(context(), timeout=3))
print(observe(lambda s: s.servo_on and s.lifecycle == pb.LIFECYCLE_STATE_READY))
```

仅测控制权和上下电时直接转第 6 节。测程序时，先从控制柜选择已批准、可在 30 秒内结束、可观察运行状态的程序，确认包含的运动和 I/O 动作均可执行。

```python
name = input("输入已上白名单的控制柜测试程序全名：").strip()
done(stub.LoadProgram(pb.LoadProgramRequest(context=context(), name=name), timeout=3))
```

确认已装入正确文件后，单独执行 `started = stub.StartProgram(context(), timeout=3)`。验收自然结束时执行 `done(started)`，核对程序完成及示教器结果。验收中途停止时，选择运行时间足够的程序，在一次独立批准的运行中保留这次的 `started`。在示教器或 `observe(lambda s: s.program_running)` 观察到运行后立即执行下列代码。

```python
done(stub.StopProgram(context(), timeout=3))
print(observe(lambda s: not s.program_running and not s.moving))
done(started, pb.COMMAND_STATE_STOPPED)
```

预期停止命令成功、原启动命令为 `STOPPED`、示教器已停。如果原程序先自然结束，此次只记录自然结束。命令超时后用已返回的 `command_id` 查询结果并核对现场，直接重新调用 `StartProgram` 会提交新的运行请求。

## 5. T1 关节点动（独立选测）

开始新的点动轮次前先完成上一轮下电收尾。静止、下电后切到 T1，在示教器选好可短距离移动的轴和方向，核对该方向的行程、工装间隙和停止余量。由现场示教员负责使能开关，观察员可触及硬件急停。完成第 1～3 节，按第 4 节设置现场核准的 T1 低速倍率（`ratio`），然后由示教员按现场规程使能伺服。T1 采用示教器使能，远程 `PowerOn` 要求自动模式。

在还未发出点动前，先准备一个短脉冲。模板 watchdog 为 300 ms。该操作只发一次启动和一次使用新幂等键的心跳，再自动发显式停止。软件定时受调度影响，现场按实际停止距离留出余量。

```python
axis = int(input("已核准的关节轴号（1～6）："))
direction = int(input("已核准的方向（1 或 -1）："))
assert axis in range(1, 7) and direction in (-1, 1)

def jog(start):
    req = pb.JogRequest(context=context(100), frame=pb.JOG_FRAME_JOINT, axis=axis, direction=direction, start=start)
    return stub.Jog(req, timeout=0.1)

def controlled_stop():
    c = pb.CommandContext(robot_id=robot_id, client_id=client, idempotency_key=uuid.uuid4().hex)
    return done(stub.Stop(pb.StopRequest(context=c, mode=pb.STOP_MODE_CONTROLLED), timeout=3))

def pulse():
    before = observe(lambda s: s.api_control and s.servo_on and not s.moving and not s.paused
                     and not s.emergency_stop and not s.alarm_active and not s.program_running
                     and s.controller_mode == pb.CONTROLLER_MODE_MANUAL and s.speed_ratio == ratio)
    t0 = time.monotonic()
    try:
        first = jog(True)
        time.sleep(0.05)
        if time.monotonic() - t0 >= 0.15:
            raise RuntimeError("点动通信延迟过高")
        heartbeat = jog(True)
        time.sleep(0.05)
    finally:
        try:
            done(jog(False))
        except (grpc.RpcError, RuntimeError, TimeoutError):
            controlled_stop()
            raise
    done(first)
    done(heartbeat)
    after = observe(lambda s: not s.moving and not s.paused)
    print("点动前后", list(before.joints.degrees), list(after.joints.degrees))

```

示教员确认现场就绪后，单独执行 `pulse()` 一次。核对启动、心跳和停止均成功，所选关节朝正确方向移动，最后读数和实际机械臂均已停稳。若没有观察到所选轴位移，则到位移验证这一步尚未通过。出现异常由示教员立即按现场规程撤销使能或急停。

## 6. 下电、释放控制和租约

确认机械臂和程序均已停止。T1 由示教员先撤销使能。伺服仍上电时执行下电，读取已更新的状态后再释放控制。当前轮只取得租约、尚未取得 API 控制时，直接从 `cancel.set()` 开始释放租约。

```python
if state().servo_on:
    done(stub.PowerOff(context(), timeout=3))

print(observe(lambda s: not s.servo_on and not s.moving and not s.program_running))
done(stub.ReleaseApiControl(context(), timeout=3))
print(observe(lambda s: not s.api_control).api_control)
cancel.set()
thread.join()
stub.ReleaseControlLease(ll.ReleaseControlLeaseRequest(**fields), timeout=3)
try:
    stub.QueryLease(ll.QueryLeaseRequest(**fields), timeout=3)
except grpc.RpcError as error:
    assert error.code() == grpc.StatusCode.PERMISSION_DENIED, error
else:
    raise RuntimeError("释放后的租约仍可查询")

channel.close()
```

核对伺服已下电、API 控制已释放，释放后的原租约返回 `PERMISSION_DENIED`。记录服务版本、命令编号、终态、厂商码及示教器读数。停止本次测试服务，将专用配置的运动和程序执行开关恢复为 `false`。已失去租约或连接时由示教员按现场规程确认停止和下电。
