# 机械臂节点客户端

Graph 宿主加载 robot 节点包，节点自动依赖包内的 `librobot_runtime.so` 和 `librobot_client.so`，通过 `robot.v1.RobotControlService` 访问 robot-manager。插件在构建时编译 `api/proto/robot/v1/` 下的 `common.proto`、`lease.proto` 和 `robot.proto`，从 `robot.proto` 生成 gRPC 桩，并将生成的 C++ 代码编入客户端库。

## 连接到 mock 服务

每个节点通过 `params.grpc.endpoint` 选择端点，通过可选的 `params.resource` 选择共享会话名称（默认 `robot`）。`grpc.robot_id` 对应服务端配置中的 `robot.id`，省略时使用资源名。例如，以下 `read_state` 参数读取一帧状态。

```json
{
  "resource": "robot",
  "samples": 1,
  "grpc": {
    "endpoint": "127.0.0.1:50051",
    "robot_id": "mock-robot-01",
    "lease_ttl_ms": 3000,
    "lease_renew_ms": 1000
  }
}
```

节点在 `Prepare()` 中自动取得会话句柄。同一进程内，相同资源名和端点共享会话，`robot_id` 和租约参数必须一致。首次创建会话时申请控制租约、获取 API 控制权并请求伺服上电。后续节点复用租约，直到最后一个节点停止或销毁，才请求受控停止、释放 API 控制权并归还租约。注册和生命周期说明见[插件说明](../../README.md)。

取得租约后，申请 API 控制权、请求上电及等待状态确认共用 `grpc.move_timeout_ms` 的启动时限（默认 30 秒）。启动错误会标出失败步骤，例如 `AcquireApiControl` 或 `PowerOn`。

`lease_ttl_ms` 默认 3000，`lease_renew_ms` 默认 1000，配置的续租间隔最多为 TTL 的三分之一。服务端的 `control_lease.ttl_ms` 决定实际租约有效期。持有人可以用 `QueryLease` 读取剩余毫秒数和 UTC 到期时间。客户端通过 `RenewControlLease` 续租，实际间隔取节点参数 `lease_renew_ms` 和服务端返回剩余有效期的三分之一中的较小值。

## 命令和传输

节点通过 `MoveJ`、`MoveL`、`MoveC`、`WriteDO` 等具名 RPC 提交命令。`target` 指定位置、工具和工件坐标系，`profile` 指定速度与过渡参数，`CommandContext` 携带机器人、调用方、租约、幂等键和超时。圆弧运动的 `via` 和 `end` 使用同一套工具和工件坐标系。

节点用返回的 `command_id` 通过 `GetCommand` 轮询终态。仅成功终态会触发节点的成功输出。`run_program` 依次调用 `LoadProgram`、`StartProgram` 并等待执行结果。`grpc.move_timeout_ms` 默认 30000，`grpc.io_timeout_ms` 默认 1000，调用也响应 Graph 的取消信号。运动、程序和 I/O 均使用 robot-manager 配置的权限及限值。

取消节点会中断正在进行的 RPC 和结果轮询。运动已提交或提交结果不确定时，客户端会另外使用 `grpc.io_timeout_ms` 的清理预算请求受控停止，再返回取消或错误。同一租约的下一条运动会等待该清理结束。停止无法确认时返回需要恢复的错误并阻止新的写入和运动。已知命令 ID 时可以用显式停止再次清理；提交回复丢失时不会重发运动，须释放该会话后重新初始化。最终释放会话仍会尝试停止和归还租约。

`stop.mode` 沿用节点定义，0 为受控停止，1 为快速停止（节点默认），2 为请求下伺服。当前 mock 和 EFORT 适配器对快速停止返回错误。

对于启用 mTLS 的服务，在 Graph 宿主进程中设置以下三个环境变量。节点和续租调用使用同一组客户端凭据。

| 环境变量 | PEM 文件 |
| --- | --- |
| `ROBOT_GRPC_CA_FILE` | 验证服务端证书的 CA |
| `ROBOT_GRPC_CLIENT_CERT_FILE` | 宿主的客户端证书链 |
| `ROBOT_GRPC_CLIENT_KEY_FILE` | 客户端证书对应的私钥 |

连接仓库自带的本地 mock 明文配置时，这三个变量均应未设置。
