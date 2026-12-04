# Graph 机器人节点插件

Graph 宿主按节点加载插件。Linux 自动加载节点依赖的 `librobot_runtime.so` 和 `librobot_client.so`，首次 `Prepare()` 创建机器人会话和控制租约。插件通过 `robot.v1.RobotControlService` 访问机器人服务，服务端与插件共享同一份[协议定义](../api/proto/robot/v1/)。

发布时用同一版本的协议构建并部署服务端和完整节点包。首次联调可从[运行节点示例](#运行节点示例)开始。

## 独立构建

在仓库根目录执行以下命令。

```sh
cmake -S plugins -B build/robot-nodes
cmake --build build/robot-nodes --target robot_plugins -j2
cmake --install build/robot-nodes --prefix "$PWD/build/robot-nodes/stage" --component Runtime
```

构建需要 Linux、CMake 3.22 及以上、C++17 编译器、Protobuf（含 `protoc`）、gRPC C++（含 `grpc_cpp_plugin`）和 nlohmann/json 头文件。

默认从 `api/proto/robot/v1/` 读取 `common.proto`、`lease.proto` 和服务入口 `robot.proto`，通过 CMake 的 `FetchContent` 导入本地 `external/graph`。独立检出这三部分时，在配置命令中用 `-DROBOT_PLUGIN_PROTO_DIR=/path/to/api/proto` 和 `-DFETCHCONTENT_SOURCE_DIR_GRAPH=/path/to/graph` 指定位置。

## 部署

构建树中的包位于 `build/robot-nodes/nodes/robot/`，安装后位于 `<prefix>/<libdir>/hf_robot/nodes/robot/`（`<libdir>` 通常为 `lib`）。部署时复制整个 `robot/` 目录，使节点及私有库保持下面的相对位置。

```text
robot/
├── lib/
│   ├── librobot_runtime.so
│   └── librobot_client.so
└── <name>/<version>/
    ├── <name>.so
    └── manifest.json
```

节点通过 `$ORIGIN/../../lib` 查找依赖，runtime 通过 `$ORIGIN` 查找同目录客户端库。发布时复制完整的 `robot/` 目录。升级已有安装时清理旧的 `robot/runtime.so`，新的 runtime 位于 `robot/lib/`。

## 注册和使用

ER7-900 现场可通过 `robot-node-test` 加载本节的节点包，在同一会话中输入节点名并按提示填写示教值。[真机逐项测试指南](../docs/testing_zh.md)

宿主沿用 Graph 的插件加载和工作流接口。宿主只链接 Graph，加载所需节点的 `.so`；节点依赖的 runtime 和客户端由动态链接器加载。

```cmake
target_link_libraries(my_graph_host PRIVATE Graph::Core)
```

以下代码展示节点注册。`spec` 为原有工作流定义，节点类型使用 `move_j`、`move_l` 等名称。宿主已加载的节点库在 `spec.plugins` 中省略。

```cpp
#include "graph/plugin/plugin_loader.h"
#include "graph/runtime/workflow_runtime.h"

graph::NodeRegistry registry;
graph::PluginLoader loader(registry);
auto loaded = loader.Load("nodes/robot/move_l/1.0.0/move_l.so", "move_l", "1.0.0");
if (!loaded.IsOk()) throw std::runtime_error(loaded.Message());

graph::MessageBus bus;
graph::GraphController controller(registry, bus);
auto workflow = controller.Create(spec);
```

## 运行节点示例

以下示例共用一台本地 mock 机器人。测试配置允许六轴在 −10°～10° 内运动，工件系 `wobj0` 的 XYZ 范围均为 −10～10 mm，允许写入 DO 7 及运行程序 `plugin-test`。在仓库根目录打开两个终端。终端 A 编译服务和节点，然后启动 mock。

```sh
cmake --preset linux-efort-release
cmake --build --preset linux-efort-release --target robot-manager robot-node-test -j4
sed -e 's/${endpoint}/127.0.0.1:50061/g' -e 's/${robot_id}/mock-robot-01/g' \
  plugins/robot_runtime/tests/mock.yaml > build/linux-efort-release/plugin-demo-mock.yaml
./build/linux-efort-release/robot-manager --config build/linux-efort-release/plugin-demo-mock.yaml
```

在终端 B 加载节点包。

```sh
./build/linux-efort-release/robot-node-test 127.0.0.1:50061 mock-robot-01 build/linux-efort-release/nodes/robot
```

如需将运动超时从默认的 30 秒改为 120 秒，在上述启动命令的节点目录后追加 `--move-timeout-ms 120000`。控制台为 `open` 和本次启动的所有节点统一设置 `grpc.move_timeout_ms`，申请 API 控制权、伺服上电准备和运行程序也使用这个时限。提交运动时，剩余时间会写入服务端命令的执行期限，超时将触发停止。

在终端 B 输入 `open`，看到 `OK open` 后，逐行输入各节的控制台示例。控制台用启动参数自动填充公共配置，节点名后的 JSON 只写节点专有参数，例如 `move_l` 的 `target` 和 `profile`。带 JSON 的命令回车即提交。后台运行的 `move_j`、`move_l`、`move_c`、`run_program` 和 `wait_di` 会打印 `STARTED`。每次输入 `wait` 最多等 1 秒，显示 `PENDING` 时可再次输入 `wait`，任务仍按原截止时间计时。结束时输入 `quit`。

## 公共配置和数据端口

### 参数填写位置与类型

Graph 工作流在 `nodes` 数组中配置节点。`id` 是工作流内唯一的节点标识，连线时用它引用节点。`type` 选择插件类型，`execution_mode` 指定执行模式，`parameters` 包含传给插件的参数。下面的节点读取一帧机器人状态。

```json
{
  "id": "sample_state",
  "type": "read_state",
  "execution_mode": "streaming",
  "parameters": {
    "grpc": {"endpoint": "127.0.0.1:50061", "robot_id": "mock-robot-01"},
    "samples": 1
  }
}
```

参数名区分大小写。整数字段使用 JSON 整数，布尔字段使用 `true` 或 `false`，数值数组使用有限数值。各节点、`grpc` 和 `profile` 只接受其参数表列出的字段。标为“无”或“—”的默认值表示必须明确提供该字段或满足表中给出的二选一条件。各插件小节的 Graph 配置示例均可直接作为 `nodes` 数组中的一个条目。

### 所有节点共用的参数

下表适用于全部 14 个节点。各节点小节另列其专有参数，`grpc.*` 字段都写在同一个 `grpc` 对象内。

| 参数                     | 类型   | 必填 | 默认值            | 范围 / 单位            | 作用与关联约束                                                                                                                                              |
| ------------------------ | ------ | ---- | ----------------- | ---------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `resource`             | 字符串 | 否   | `"robot"`       | 非空                   | 进程内机器人会话的资源名。同一 `resource` 和 `grpc.endpoint` 复用会话及控制租约。省略 `grpc.robot_id` 时也用此值作为机器人 ID。                       |
| `grpc`                 | 对象   | 是   | 无                | 包含下面列出的连接字段 | 连接 robot-manager。创建会话时会申请租约、取得 API 控制权并请求伺服上电。                                                                                   |
| `grpc.endpoint`        | 字符串 | 是   | 无                | 非空服务端地址         | 与服务端监听端点对应，如 `127.0.0.1:50061`。本文可运行的示例使用本地 mock 服务。                                                                          |
| `grpc.robot_id`        | 字符串 | 否   | `resource` 的值 | 非空                   | 对应服务端 YAML 的 `robot.id`。例如 mock 为 `mock-robot-01`，本项目 ER7 配置为 `er7-900-01`。共享会话的节点必须一致。                                 |
| `grpc.lease_ttl_ms`    | 整数   | 否   | `3000`          | 300～60000 ms          | 客户端用于校验续租间隔和共享会话一致性的租约设置。实际租约有效期由服务端 `control_lease.ttl_ms` 决定。                                                    |
| `grpc.lease_renew_ms`  | 整数   | 否   | `1000`          | 10～20000 ms           | 续租间隔，同时必须满足 `lease_renew_ms <= lease_ttl_ms / 3`。实际续租会结合服务端返回的剩余有效期提前进行。共享会话的两个租约字段须一致。                 |
| `grpc.move_timeout_ms` | 整数   | 否   | `30000`         | 1～3600000 ms          | MoveJ/MoveL/MoveC 和运行程序的总时限。剩余预算写入服务端请求，到期仍未确认完成的活动运动会触发停止。首次会话申请 API 控制权、请求上电和等待就绪也使用此值。 |
| `grpc.io_timeout_ms`   | 整数   | 否   | `1000`          | 1～5000 ms             | 普通控制、单次状态和数字 I/O 调用的时限。运动取消或超时后的停止清理另用此预算。报警查询取它与 `move_timeout_ms` 的较大值。                                |

下面的 `read_state` 示例列出全部公共参数。`resource`、`grpc` 和该节点的采样帧数 `samples` 都写在 `parameters` 中。

```json
{
  "id": "read_state_once",
  "type": "read_state",
  "execution_mode": "streaming",
  "parameters": {
    "resource": "robot",
    "grpc": {
      "endpoint": "127.0.0.1:50061",
      "robot_id": "mock-robot-01",
      "lease_ttl_ms": 3000,
      "lease_renew_ms": 1000,
      "move_timeout_ms": 120000,
      "io_timeout_ms": 1000
    },
    "samples": 1
  }
}
```

Graph 的回调截止时间如果更早，会进一步限制调用时长。`run_program` 的加载和执行共用一次运动预算。`wait_di.timeout_ms` 限制整个等待过程，每次读 DI 还受 `grpc.io_timeout_ms` 约束。增大 `move_timeout_ms` 会延长允许的运动时间，停止清理使用 `io_timeout_ms`。首个创建共享会话的节点决定会话启动与最终释放时的超时配置，后续节点执行命令时使用各自的调用参数。

### 配置、输入载荷和输出载荷

| 对象                | 提供方与时机                                   | 内容与用途                                                                                          |
| ------------------- | ---------------------------------------------- | --------------------------------------------------------------------------------------------------- |
| 节点 `parameters` | Graph 工作流配置，在节点准备前提供             | `grpc`、工具工件、速度、静态目标、I/O 通道等。每个节点的表格描述这些字段。                        |
| `in` 输入载荷     | 上游节点通过数据边发送，或宿主调用节点输入接口 | 静态命令使用输入触发执行。运动节点选择 `target_from_input` 后，从输入对象的指定顶层字段读取终点。 |
| `out` 输出载荷    | 节点成功完成后产生                             | 运动及写入、控制节点转发原输入，查询节点输出所查得的数据。失败时返回错误状态。                      |

`read_state` 是源节点，通过 `out` 产生状态。其他 13 个节点都是 `task_once`，每次工作流运行最多激活一次，`in` 可接至多一条数据边。启动依赖用 `depends_on` 指定，命令节点执行所需的触发缓冲区通过 `edges` 或宿主的 `PushBuffer` 提供。`depends_on` 满足后，命令节点仍会等待 `in` 数据。`read_state` 使用 `streaming`，命令节点显式使用 `per_input`。

`target_from_input` 支持上游对象的顶层字段名。例如配置 `"target_from_input":"next_pose"` 时，输入载荷应含 `{"next_pose":[2,0,1,0,0,0]}`。字段名按字面查找，包含点号的名称也按完整键名查找。动态目标与静态 `target` 必须二选一。输入中的其他字段随成功输出一起传递，`profile`、`tool`、`work_object` 和圆弧 `via` 则来自节点配置。

上游提供所需的一帧数据后，应发送流结束事件（EOS），让框架结束下游命令节点的输入处理。`read_state` 设置 `samples: 1` 会自动发送一帧和 EOS。命令节点收到第二帧会返回 `task received more than one activation`。需要执行多个运动点时，分别配置运动节点并连接数据边。

### robot-node-test 的参数与输入

| 启动参数                           | 必填 / 默认           | 用途                                                                                                       |
| ---------------------------------- | --------------------- | ---------------------------------------------------------------------------------------------------------- |
| `ENDPOINT`                       | 必填，第 1 个位置参数 | 自动写入每个节点的 `grpc.endpoint`。                                                                     |
| `ROBOT_ID`                       | 必填，第 2 个位置参数 | 自动写入每个节点的 `grpc.robot_id`。                                                                     |
| `PLUGIN_DIRECTORY`               | 必填，第 3 个位置参数 | 包含各节点版本目录和私有库的 `nodes/robot` 路径。                                                        |
| `--move-timeout-ms MILLISECONDS` | 可选，默认 `30000`  | 放在节点目录之后，接受 1～3600000 ms。统一设置本会话所有节点的 `grpc.move_timeout_ms`，也用于 `open`。 |

完整的 120 秒 mock 启动示例。

```sh
./build/linux-efort-release/robot-node-test \
  127.0.0.1:50061 mock-robot-01 \
  build/linux-efort-release/nodes/robot \
  --move-timeout-ms 120000
```

| 控制台输入      | 使用方式与结果                                                                                       |
| --------------- | ---------------------------------------------------------------------------------------------------- |
| `open`        | 无参数，创建会话、申请 API 控制权并上电，成功打印 `OK open`。                                      |
| `NODE {JSON}` | 每行输入节点名和该节点专有参数。连接参数由启动命令注入，输入中带 `grpc` 或 `resource` 会被拒绝。 |
| `NODE`        | 进入交互参数填写，按控制台提示逐项输入。运动、输出写入和运行程序需要输入 `send` 确认。             |
| `wait`        | 无参数，收取后台节点结果，每次最多等待 1 秒。显示 `PENDING` 时可再次调用，原截止时间持续计时。     |
| `quit`        | 无参数，取消待完成任务、清理会话并退出。                                                             |

控制台给每个命令节点的 `in` 传入 `{}`，因此成功转发输入的节点显示 `OK 节点名 {}`。控制台可测试静态 `target`，`target_from_input` 的运行示例见[完整动态目标工作流](#完整动态目标工作流)。动态输入也可由 Graph 宿主提供参数对象缓冲区。`STARTED` 表示后台回调已启动，`OK` 表示成功完成，节点调用失败时，`ERROR` 后显示状态码及原因。命令行 JSON 解析等错误显示原因和代码位置。

| 功能                 | 节点                                                                                                                                                                                                      |
| -------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| 采样、报警和 I/O     | [`read_state`](#read_state-采集机器人状态)、[`read_alarms`](#read_alarms-读取当前报警)、[`io_read`](#io_read-读取数字电平)、[`io_write`](#io_write-写入数字输出)、[`wait_di`](#wait_di-等待输入电平) |
| 速度、故障复位和程序 | [`set_speed`](#set_speed-设置全局速度倍率)、[`clear_fault`](#clear_fault-复位普通报警)、[`run_program`](#run_program-执行控制柜程序)                                                                   |
| 点位运动和运动控制   | [`move_j`](#move_j-关节运动)、[`move_l`](#move_l-直线运动)、[`move_c`](#move_c-圆弧运动)、[`hold`](#hold-暂停运动)、[`resume`](#resume-恢复运动)、[`stop`](#stop-停止运动)                          |

连接 mTLS 服务所需的证书环境变量见客户端文档。[客户端与 TLS 配置](robot_runtime/client/README.md)

## 采样、报警和 I/O 节点

以下 Graph 节点使用相同的 `resource` 和 `grpc` 连接设置。控制台示例在已输入 `open` 的 mock 会话中执行。插件测试配置允许写 DO 7，DI 7 初始为低电平，写 DO 7 只改变输出。[公共配置和数据端口](#公共配置和数据端口)

### `read_state` 采集机器人状态

| 参数            | 类型 | 必填 | 默认值 | 范围 / 单位   | 作用                                                                                                       |
| --------------- | ---- | ---- | ------ | ------------- | ---------------------------------------------------------------------------------------------------------- |
| `samples`     | 整数 | 是   | 无     | 0～1000000 帧 | 正数指定输出帧数，完成后发送流结束事件（EOS）。填 0 时持续采样，直到工作流停止、取消、到达截止时间或出错。 |
| `interval_ms` | 整数 | 否   | 100    | 1～60000 ms   | 首帧立即读取，此后每成功输出一帧，等待指定间隔再发起下次读取。                                             |

**数据端口** 源节点，无 `in`。`out` 每次输出一个 `robot.RobotSnapshot` 对象。缓冲区元数据为 `schema_version=1`、`stream_id="robot/state/pose"`、服务端快照序号 `sequence` 和服务端观测时间 `timestamp_ns`（Unix 时间戳，纳秒）。查询快于服务端状态更新时，两帧可有相同的序号和观测时间。控制台只显示下面的 JSON 载荷。

| 输出字段      | 类型           | 单位与含义                                                                    |
| ------------- | -------------- | ----------------------------------------------------------------------------- |
| `joints`    | 数值数组       | 实际关节角，单位为度。六轴机器人按 J1～J6 排列。                              |
| `pose`      | 6 个数值的数组 | 实际 TCP 位姿，顺序为 X、Y、Z（mm）和 A、B、C（°）。EFORT 驱动使用基坐标系。 |
| `x`         | 数值           | TCP 的 X 坐标（mm），等于 `pose[0]`。                                       |
| `y`         | 数值           | TCP 的 Y 坐标（mm），等于 `pose[1]`。                                       |
| `z`         | 数值           | TCP 的 Z 坐标（mm），等于 `pose[2]`。                                       |
| `moving`    | 布尔值         | 机器人当前是否在运动。                                                        |
| `connected` | 布尔值         | 服务是否已连接机器人控制器。                                                  |
| `servo_on`  | 布尔值         | 伺服是否已上电。                                                              |

**Graph 有限采样**，读取三帧。

```json
{
  "id": "read_three_states",
  "type": "read_state",
  "execution_mode": "streaming",
  "parameters": {
    "resource": "robot",
    "grpc": {
      "endpoint": "127.0.0.1:50061",
      "robot_id": "mock-robot-01",
      "lease_ttl_ms": 3000,
      "lease_renew_ms": 1000,
      "move_timeout_ms": 120000,
      "io_timeout_ms": 1000
    },
    "samples": 3,
    "interval_ms": 100
  }
}
```

**Graph 连续采样**，每次输出后间隔 500 毫秒再读。

```json
{
  "id": "monitor_state",
  "type": "read_state",
  "execution_mode": "streaming",
  "parameters": {
    "resource": "robot",
    "grpc": {
      "endpoint": "127.0.0.1:50061",
      "robot_id": "mock-robot-01",
      "lease_ttl_ms": 3000,
      "lease_renew_ms": 1000,
      "move_timeout_ms": 120000,
      "io_timeout_ms": 1000
    },
    "samples": 0,
    "interval_ms": 500
  }
}
```

**控制台输入**。控制台每条命令读取一帧，省略 `samples` 时自动填 1，显式传入其他值会报错。

```text
read_state {"samples":1}
```

**控制台输出示例**，取自 mock 初始零位且已完成 `open` 的情形。

```console
OK read_state {"connected":true,"joints":[0.0,0.0,0.0,0.0,0.0,0.0],"moving":false,"pose":[0.0,0.0,0.0,0.0,0.0,0.0],"servo_on":true,"x":0.0,"y":0.0,"z":0.0}
```

### `read_alarms` 读取当前报警

| 参数                 | 类型   | 必填 | 默认值      | 范围 / 单位                 | 作用                                         |
| -------------------- | ------ | ---- | ----------- | --------------------------- | -------------------------------------------- |
| `grpc`（公共）     | 对象   | 是   | 无          | 至少包含非空的 `endpoint` | 指定报警查询的服务端，嵌套字段见公共参数表。 |
| `resource`（公共） | 字符串 | 否   | `"robot"` | 非空                        | 指定共享会话资源。                           |

**数据端口** `in` 接收一次触发，载荷无必需字段。`out` 沿用输入缓冲区的流名、序号、时间戳和版本，类型变为 `robot.Alarms`，载荷是报警对象数组。当前无报警时为空数组 `[]`。EFORT 查询详情时可能需要下载控制器日志。RPC 使用 `grpc.move_timeout_ms` 与 `grpc.io_timeout_ms` 中的较大值，默认 30000 毫秒，Graph 的更早截止时间仍生效。

| 每项输出字段 | 类型   | 含义                                   |
| ------------ | ------ | -------------------------------------- |
| `code`     | 整数   | 控制器报警码，按机型及控制器手册查询。 |
| `severity` | 整数   | 服务端提供的报警严重度数值。           |
| `message`  | 字符串 | 控制器或驱动返回的报警描述。           |

**Graph 配置**

```json
{
  "id": "check_alarms",
  "type": "read_alarms",
  "execution_mode": "per_input",
  "parameters": {
    "resource": "robot",
    "grpc": {
      "endpoint": "127.0.0.1:50061",
      "robot_id": "mock-robot-01",
      "lease_ttl_ms": 3000,
      "lease_renew_ms": 1000,
      "move_timeout_ms": 120000,
      "io_timeout_ms": 1000
    }
  }
}
```

**控制台输入**

```text
read_alarms {}
```

**控制台输出**，mock 无当前报警时为以下结果。

```console
OK read_alarms []
```

### `io_read` 读取数字电平

| 参数        | 类型   | 必填 | 默认值   | 范围 / 单位          | 作用                                                                                   |
| ----------- | ------ | ---- | -------- | -------------------- | -------------------------------------------------------------------------------------- |
| `kind`    | 字符串 | 否   | `"di"` | `"di"` 或 `"do"` | 选择数字输入（DI）或数字输出（DO）。                                                   |
| `channel` | 整数   | 是   | 无       | 0～65535，通道号     | 从 0 起算。EFORT 和仓库 mock 驱动支持 0～175，实际通道对应关系取决于接线和控制器配置。 |

**数据端口** `in` 接收一次读取触发，载荷无必需字段，通道及类型取自节点配置。`out` 沿用输入的流名、序号、时间戳和版本，类型变为 `robot.DigitalValue`，载荷是单个布尔值。高电平返回 `true`，低电平返回 `false`。

**Graph 配置**，读取 7 号数字输入。读取同号数字输出时将 `kind` 改为 `"do"`。

```json
{
  "id": "read_di_7",
  "type": "io_read",
  "execution_mode": "per_input",
  "parameters": {
    "resource": "robot",
    "grpc": {
      "endpoint": "127.0.0.1:50061",
      "robot_id": "mock-robot-01",
      "lease_ttl_ms": 3000,
      "lease_renew_ms": 1000,
      "move_timeout_ms": 120000,
      "io_timeout_ms": 1000
    },
    "channel": 7,
    "kind": "di"
  }
}
```

**控制台输入**，依次读取 DI 7 和 DO 7。

```text
io_read {"channel":7}
io_read {"kind":"do","channel":7}
```

**控制台输出**，mock 刚启动时二者均为低电平。

```console
OK io_read false
OK io_read false
```

### `io_write` 写入数字输出

| 参数        | 类型   | 必填 | 默认值 | 范围 / 单位           | 作用                                                                                                   |
| ----------- | ------ | ---- | ------ | --------------------- | ------------------------------------------------------------------------------------------------------ |
| `channel` | 整数   | 是   | 无     | 0～65535，DO 通道号   | 从 0 起算，EFORT 和仓库 mock 驱动支持 0～175。该通道须列入服务端 `limits.writable_digital_outputs`。 |
| `value`   | 布尔值 | 是   | 无     | `true` 或 `false` | 写入的目标电平，分别为高、低。                                                                         |

**数据端口** `in` 接收一次写入触发，载荷无必需字段，通道和目标电平都由节点配置决定。成功时 `out` 转发输入的类型、载荷和元数据。控制台的触发载荷是 `{}`，因此写入成功时显示 `{}`。要查看 DO 的实际读回值，可接着执行 `io_read`。

**Graph 配置**，将 mock 的 DO 7 置为高电平。

```json
{
  "id": "set_do_7",
  "type": "io_write",
  "execution_mode": "per_input",
  "parameters": {
    "resource": "robot",
    "grpc": {
      "endpoint": "127.0.0.1:50061",
      "robot_id": "mock-robot-01",
      "lease_ttl_ms": 3000,
      "lease_renew_ms": 1000,
      "move_timeout_ms": 120000,
      "io_timeout_ms": 1000
    },
    "channel": 7,
    "value": true
  }
}
```

**控制台输入**，先置高并读回，再恢复为低电平并读回。

```text
io_write {"channel":7,"value":true}
io_read {"kind":"do","channel":7}
io_write {"channel":7,"value":false}
io_read {"kind":"do","channel":7}
```

**控制台输出**

```console
OK io_write {}
OK io_read true
OK io_write {}
OK io_read false
```

### `wait_di` 等待输入电平

| 参数           | 类型   | 必填 | 默认值 | 范围 / 单位           | 作用                                                                                         |
| -------------- | ------ | ---- | ------ | --------------------- | -------------------------------------------------------------------------------------------- |
| `channel`    | 整数   | 是   | 无     | 0～65535，DI 通道号   | 指定要监测的数字输入通道。EFORT 和仓库 mock 驱动支持 0～175。                                |
| `value`      | 布尔值 | 是   | 无     | `true` 或 `false` | 要等到的电平。节点首次读到该电平即可成功。                                                   |
| `timeout_ms` | 整数   | 是   | 无     | 1～3600000 ms         | 整次等待的最长时间。Graph 截止时间更早时优先，每次 DI 查询也受 `grpc.io_timeout_ms` 限制。 |

**数据端口** `in` 接收一次等待触发，载荷无必需字段，通道和目标电平取自配置。节点读到不匹配的电平后等待约 5 毫秒再查。匹配成功时，`out` 转发输入的类型、载荷和元数据。超时、读取失败或工作流取消均中止等待，并向上层返回相应错误。

**Graph 配置**，等待 mock 的 DI 7 为低电平。

```json
{
  "id": "wait_di_7_low",
  "type": "wait_di",
  "execution_mode": "per_input",
  "parameters": {
    "resource": "robot",
    "grpc": {
      "endpoint": "127.0.0.1:50061",
      "robot_id": "mock-robot-01",
      "lease_ttl_ms": 3000,
      "lease_renew_ms": 1000,
      "move_timeout_ms": 120000,
      "io_timeout_ms": 1000
    },
    "channel": 7,
    "value": false,
    "timeout_ms": 1000
  }
}
```

**控制台匹配示例**。mock 的 DI 7 初始为 `false`，用 `wait` 收取已启动任务的结果。

```text
wait_di {"channel":7,"value":false,"timeout_ms":1000}
wait
```

```console
STARTED wait_di
OK wait_di {}
```

**控制台超时示例（预期失败）**。在 DI 7 保持低电平时等待高电平，控制台先显示 `STARTED wait_di`，收取结果时显示 `ERROR wait_di code=5` 和具体超时信息。若任务尚未结束，一次 `wait` 最多等一秒，看到 `PENDING wait_di` 后可以再次输入 `wait`。

```text
wait_di {"channel":7,"value":true,"timeout_ms":250}
wait
```

等待期间取消 Graph 工作流时，节点返回取消状态。在控制台退出时，若后台等待仍未结束，控制台会取消它并收取结果。

## 速度、故障复位和程序节点

### `set_speed` 设置全局速度倍率

| 参数      | 类型 | 必填 | 默认值 | 范围和单位  | 作用                                                                    |
| --------- | ---- | ---- | ------ | ----------- | ----------------------------------------------------------------------- |
| `ratio` | 整数 | 是   | 无     | 1～100（%） | 设置控制器的全局速度倍率。每条运动的速度仍由该运动的 `profile` 指定。 |

此外须配置 `grpc.endpoint`。本示例的服务端将 `limits.maximum_joint_speed_percent` 设为 20，因此允许 1%～20%。例如，`ratio: 30` 符合节点的参数范围，提交到此服务时会被拒绝。EFORT 控制器在 T1 模式下还受手动低速上限约束。倍率设置使用 `grpc.io_timeout_ms`。[公共配置和数据端口](#公共配置和数据端口)

**输入与输出**　`in` 接收触发缓冲区，对载荷字段无要求。`ratio` 在节点配置中指定。服务端确认设置成功后，`out` 原样转发输入缓冲区的类型和载荷。

**Graph 配置**

```json
{
  "id": "set_speed_ratio",
  "type": "set_speed",
  "execution_mode": "per_input",
  "parameters": {
    "resource": "robot",
    "grpc": {
      "endpoint": "127.0.0.1:50061",
      "robot_id": "mock-robot-01",
      "lease_ttl_ms": 3000,
      "lease_renew_ms": 1000,
      "move_timeout_ms": 120000,
      "io_timeout_ms": 1000
    },
    "ratio": 10
  }
}
```

**mock 控制台输入**

```text
set_speed {"ratio":10}
```

**预期输出**

```console
OK set_speed {}
```

### `clear_fault` 复位普通报警

| 参数             | 类型 | 必填 | 默认值 | 范围和单位                      | 作用                                         |
| ---------------- | ---- | ---- | ------ | ------------------------------- | -------------------------------------------- |
| `grpc`（公共） | 对象 | 是   | 无     | 至少包含非空字符串 `endpoint` | 指定接收复位请求的服务。此节点没有专有参数。 |

复位使用 `grpc.io_timeout_ms`。服务端要求控制器已连接、状态已知、租约有效，并且急停已解除。先记录报警并排除成因，复位后可用 `read_alarms` 查看仍存在的报警。[公共配置和数据端口](#公共配置和数据端口)

**输入与输出**　`in` 接收触发缓冲区，对载荷字段无要求。复位成功后，`out` 原样转发输入缓冲区的类型和载荷。报警详情由 `read_alarms` 单独返回。

**Graph 配置**

```json
{
  "id": "reset_fault",
  "type": "clear_fault",
  "execution_mode": "per_input",
  "parameters": {
    "resource": "robot",
    "grpc": {
      "endpoint": "127.0.0.1:50061",
      "robot_id": "mock-robot-01",
      "lease_ttl_ms": 3000,
      "lease_renew_ms": 1000,
      "move_timeout_ms": 120000,
      "io_timeout_ms": 1000
    }
  }
}
```

**mock 控制台输入**

```text
clear_fault {}
read_alarms {}
```

**预期输出**　默认 mock 没有报警，复位调用成功，随后查询返回空列表。

```console
OK clear_fault {}
OK read_alarms []
```

### `run_program` 执行控制柜程序

| 参数     | 类型   | 必填 | 默认值 | 范围和单位                         | 作用                                                                 |
| -------- | ------ | ---- | ------ | ---------------------------------- | -------------------------------------------------------------------- |
| `name` | 字符串 | 是   | 无     | 非空，须与允许名单中的名称完全一致 | 指定控制柜上要加载并运行的程序。若名单中含文件扩展名，此处也须填写。 |

此外须配置 `grpc.endpoint`。服务端仅允许加载 `limits.approved_programs` 中列出的程序，且要求 `limits.program_execution_enabled: true`。启动还要求 `limits.motion_enabled: true`、有效的关节限位及控制租约，机器人已在自动模式下由 API 控制、伺服上电、静止就绪，无急停或报警。本节 mock 已开启这两项许可并允许 `plugin-test`。[示例服务配置](robot_runtime/tests/mock.yaml)

**输入与输出**　`in` 接收触发缓冲区，对载荷字段无要求。程序名由节点配置指定。节点依次提交 `LoadProgram`、`StartProgram` 并等待程序执行结束，两阶段共用 `grpc.move_timeout_ms`（默认 30 秒），Graph 设置了更早的截止时间时以该时间为准。服务端报告程序成功结束后，`out` 原样转发输入缓冲区的类型和载荷。加载失败、执行失败或超时都会返回错误。[公共配置和数据端口](#公共配置和数据端口)

**Graph 配置**

```json
{
  "id": "run_test_program",
  "type": "run_program",
  "execution_mode": "per_input",
  "parameters": {
    "resource": "robot",
    "grpc": {
      "endpoint": "127.0.0.1:50061",
      "robot_id": "mock-robot-01",
      "lease_ttl_ms": 3000,
      "lease_renew_ms": 1000,
      "move_timeout_ms": 120000,
      "io_timeout_ms": 1000
    },
    "name": "plugin-test"
  }
}
```

**mock 控制台输入**

```text
run_program {"name":"plugin-test"}
wait
```

**预期输出**　提交后显示 `STARTED`，取得成功终态后显示 `OK`。若某次 `wait` 显示 `PENDING run_program`，可继续输入 `wait` 查询。

```console
STARTED run_program
OK run_program {}
```

## 点位运动和运动控制节点

三个运动节点均为单点运动。运动速度写在静态配置的 `profile` 内，还须满足服务端的工位速度上限。以下坐标、关节角和速度均用于本文的六轴 mock。

静态目标写在 `target`。动态目标通过 Graph 数据边从上游 `out` 传给运动节点的 `in`。`target_from_input` 是输入参数对象的**顶层字段名**，按原名匹配，不解析 JSON 路径。例如 `"target_from_input":"goal.pose"` 会查找名为 `goal.pose` 的单个键。上游应发出对象载荷，UTF-8 文本形式的 JSON 无法作为动态目标。只有终点可从输入读取，`profile`、`tool`、`work_object` 和圆弧的 `via` 均在配置时确定。节点成功完成后，`out` 保留输入的数据类型和载荷。执行失败时没有成功输出。

普通 `robot-node-test` 把命令行 JSON 用作节点参数，每次触发传入的载荷均为 `{}`。用控制台验证静态目标，用下文的 Graph 动态配置与数据边验证运行时输入。`STARTED` 表示后台回调已启动。`wait` 最多等待一秒，显示 `PENDING` 时可再次输入 `wait` 收取结果。

### `move_j` 关节运动

按轴序移动到绝对关节角。ER7-900 和示例 mock 均使用六轴。完成后可从 `read_state` 的 `joints` 核对关节反馈。

| 字段                      | 类型     | 必填   | 默认      | 范围及单位                | 用途及条件                                                                                          |
| ------------------------- | -------- | ------ | --------- | ------------------------- | --------------------------------------------------------------------------------------------------- |
| `target`                | 数值数组 | 二选一 | —        | 1～64 个有限数，单位 °   | 按 J1 至末轴给出绝对关节角。轴数须与控制器一致，角度须在各轴限位内。与 `target_from_input` 互斥。 |
| `target_from_input`     | 字符串   | 二选一 | —        | 非空顶层字段名            | 从 `in` 对象读取与 `target` 同格式、同单位的数组。与 `target` 互斥。                          |
| `profile`               | 对象     | 是     | —        | 静态配置                  | 指定本次运动的速度和到点过渡参数。                                                                  |
| `profile.speed_percent` | 整数     | 是     | —        | 1～100 %                  | 本次关节运动速度百分比。                                                                            |
| `profile.blend`         | 数值     | 否     | `0`     | 仅 `0`                  | 在目标点停稳。                                                                                      |
| `tool`                  | 字符串   | 否     | `tool0` | 非空                      | 控制器上的工具名称。                                                                                |
| `work_object`           | 字符串   | 否     | `wobj0` | 非空                      | 控制器上的工件坐标系名称。                                                                          |
| `grpc`                  | 对象     | 是     | —        | 至少含非空的 `endpoint` | 连接 robot-manager。[公共字段明细](#公共配置和数据端口)                                              |
| `resource`              | 字符串   | 否     | `robot` | 非空                      | 指定进程内共享会话的资源名。                                                                        |

**Graph 静态目标配置**

```json
{
  "id": "move_j_static",
  "type": "move_j",
  "execution_mode": "per_input",
  "parameters": {
    "resource": "robot",
    "grpc": {
      "endpoint": "127.0.0.1:50061",
      "robot_id": "mock-robot-01",
      "lease_ttl_ms": 3000,
      "lease_renew_ms": 1000,
      "move_timeout_ms": 120000,
      "io_timeout_ms": 1000
    },
    "target": [1, 0, 0, 0, 0, 0],
    "profile": {
      "speed_percent": 5,
      "blend": 0
    },
    "tool": "tool0",
    "work_object": "wobj0"
  }
}
```

**Graph 动态目标配置**

```json
{
  "id": "move_j_from_input",
  "type": "move_j",
  "execution_mode": "per_input",
  "parameters": {
    "resource": "robot",
    "grpc": {
      "endpoint": "127.0.0.1:50061",
      "robot_id": "mock-robot-01",
      "lease_ttl_ms": 3000,
      "lease_renew_ms": 1000,
      "move_timeout_ms": 120000,
      "io_timeout_ms": 1000
    },
    "target_from_input": "joints",
    "profile": {
      "speed_percent": 5,
      "blend": 0
    },
    "tool": "tool0",
    "work_object": "wobj0"
  }
}
```

**端口与载荷示例**　`in` 接收一次触发。静态模式直接使用配置中的目标，动态模式读取表中指定的顶层字段。运动成功完成后 `out` 转发原输入。

| 配置方式 | Graph `in` 载荷                         | 成功时 Graph `out` 载荷                 |
| -------- | ----------------------------------------- | ----------------------------------------- |
| 静态     | `{"job":"mock"}`                        | `{"job":"mock"}`                        |
| 动态     | `{"joints":[1,0,0,0,0,0],"job":"mock"}` | `{"joints":[1,0,0,0,0,0],"job":"mock"}` |

**mock 控制台**

```text
move_j {"target":[1,0,0,0,0,0],"profile":{"speed_percent":5}}
wait
```

预期先显示 `STARTED move_j`，完成后由 `wait` 显示 `OK move_j {}`。

### `move_l` 直线运动

令工具中心点（TCP）沿直线到达目标位姿。服务端要求已配置对应工件坐标系的 XYZ 边界，`work_object` 须与 `cartesian_workspace.frame` 一致。EFORT 的 `read_state.pose` 使用基坐标系，作为有偏移工件系的目标前需先做坐标变换。示例 mock 使用 `wobj0`，可通过 `read_state.pose` 核对终点。

| 字段                            | 类型     | 必填   | 默认      | 范围及单位                       | 用途及条件                                                                                              |
| ------------------------------- | -------- | ------ | --------- | -------------------------------- | ------------------------------------------------------------------------------------------------------- |
| `target`                      | 数值数组 | 二选一 | —        | 6 个有限数，XYZ 为 mm，ABC 为 ° | TCP 在工件坐标系中的终点，顺序为 `[X,Y,Z,A,B,C]`，ABC 为控制器欧拉角。与 `target_from_input` 互斥。 |
| `target_from_input`           | 字符串   | 二选一 | —        | 非空顶层字段名                   | 从 `in` 对象读取与 `target` 同格式、同单位的数组。与 `target` 互斥。                              |
| `profile`                     | 对象     | 是     | —        | 静态配置                         | 指定本次运动的速度和到点过渡参数。                                                                      |
| `profile.speed_mm_per_second` | 整数     | 是     | —        | 1～10000 mm/s                    | 本次 TCP 路径的指令速度。                                                                               |
| `profile.blend_mm`            | 数值     | 否     | `0`     | 仅 0 mm                          | 在终点停稳。                                                                                            |
| `tool`                        | 字符串   | 否     | `tool0` | 非空                             | 控制器上的工具名称。                                                                                    |
| `work_object`                 | 字符串   | 否     | `wobj0` | 非空                             | 控制器上的工件坐标系名称。                                                                              |
| `grpc`                        | 对象     | 是     | —        | 至少含非空的 `endpoint`        | 连接 robot-manager。[公共字段明细](#公共配置和数据端口)                                                  |
| `resource`                    | 字符串   | 否     | `robot` | 非空                             | 指定进程内共享会话的资源名。                                                                            |

**Graph 静态目标配置**

```json
{
  "id": "move_l_static",
  "type": "move_l",
  "execution_mode": "per_input",
  "parameters": {
    "resource": "robot",
    "grpc": {
      "endpoint": "127.0.0.1:50061",
      "robot_id": "mock-robot-01",
      "lease_ttl_ms": 3000,
      "lease_renew_ms": 1000,
      "move_timeout_ms": 120000,
      "io_timeout_ms": 1000
    },
    "target": [2, 0, 1, 0, 0, 0],
    "profile": {
      "speed_mm_per_second": 5,
      "blend_mm": 0
    },
    "tool": "tool0",
    "work_object": "wobj0"
  }
}
```

**Graph 动态目标配置**

```json
{
  "id": "move_l_from_input",
  "type": "move_l",
  "execution_mode": "per_input",
  "parameters": {
    "resource": "robot",
    "grpc": {
      "endpoint": "127.0.0.1:50061",
      "robot_id": "mock-robot-01",
      "lease_ttl_ms": 3000,
      "lease_renew_ms": 1000,
      "move_timeout_ms": 120000,
      "io_timeout_ms": 1000
    },
    "target_from_input": "next_pose",
    "profile": {
      "speed_mm_per_second": 5,
      "blend_mm": 0
    },
    "tool": "tool0",
    "work_object": "wobj0"
  }
}
```

**端口与载荷示例**　`in` 接收一次触发。静态模式直接使用配置中的目标，动态模式读取表中指定的顶层字段。运动成功完成后 `out` 转发原输入。

| 配置方式 | Graph `in` 载荷                            | 成功时 Graph `out` 载荷                    |
| -------- | -------------------------------------------- | -------------------------------------------- |
| 静态     | `{"job":"mock"}`                           | `{"job":"mock"}`                           |
| 动态     | `{"next_pose":[2,0,1,0,0,0],"job":"mock"}` | `{"next_pose":[2,0,1,0,0,0],"job":"mock"}` |

**mock 控制台**

```text
move_l {"target":[2,0,1,0,0,0],"profile":{"speed_mm_per_second":5}}
wait
```

预期先显示 `STARTED move_l`，完成后由 `wait` 显示 `OK move_l {}`。

### `move_c` 圆弧运动

从当前 TCP 位姿经过 `via` 到达终点。服务端按 `cartesian_workspace.frame` 检查经由点和终点的 XYZ 边界，两点须使用同一工具及工件坐标系。示例接上一节的直线运动，起点为 `[2,0,1,0,0,0]`。

| 字段                            | 类型     | 必填   | 默认      | 范围及单位                       | 用途及条件                                                                                              |
| ------------------------------- | -------- | ------ | --------- | -------------------------------- | ------------------------------------------------------------------------------------------------------- |
| `via`                         | 数值数组 | 是     | —        | 6 个有限数，XYZ 为 mm，ABC 为 ° | 静态圆弧经由点。顺序、单位、工具和坐标系同终点。动态终点也须配置 `via`。                              |
| `target`                      | 数值数组 | 二选一 | —        | 6 个有限数，XYZ 为 mm，ABC 为 ° | TCP 在工件坐标系中的终点，顺序为 `[X,Y,Z,A,B,C]`，ABC 为控制器欧拉角。与 `target_from_input` 互斥。 |
| `target_from_input`           | 字符串   | 二选一 | —        | 非空顶层字段名                   | 从 `in` 对象读取与 `target` 同格式、同单位的数组。与 `target` 互斥。                              |
| `profile`                     | 对象     | 是     | —        | 静态配置                         | 指定本次运动的速度和到点过渡参数。                                                                      |
| `profile.speed_mm_per_second` | 整数     | 是     | —        | 1～10000 mm/s                    | 本次 TCP 路径的指令速度。                                                                               |
| `profile.blend_mm`            | 数值     | 否     | `0`     | 仅 0 mm                          | 在终点停稳。                                                                                            |
| `tool`                        | 字符串   | 否     | `tool0` | 非空                             | 控制器上的工具名称。                                                                                    |
| `work_object`                 | 字符串   | 否     | `wobj0` | 非空                             | 控制器上的工件坐标系名称。                                                                              |
| `grpc`                        | 对象     | 是     | —        | 至少含非空的 `endpoint`        | 连接 robot-manager。[公共字段明细](#公共配置和数据端口)                                                  |
| `resource`                    | 字符串   | 否     | `robot` | 非空                             | 指定进程内共享会话的资源名。                                                                            |

**Graph 静态目标配置**

```json
{
  "id": "move_c_static",
  "type": "move_c",
  "execution_mode": "per_input",
  "parameters": {
    "resource": "robot",
    "grpc": {
      "endpoint": "127.0.0.1:50061",
      "robot_id": "mock-robot-01",
      "lease_ttl_ms": 3000,
      "lease_renew_ms": 1000,
      "move_timeout_ms": 120000,
      "io_timeout_ms": 1000
    },
    "via": [3, 1, 1, 0, 0, 0],
    "target": [4, 0, 1, 0, 0, 0],
    "profile": {
      "speed_mm_per_second": 5,
      "blend_mm": 0
    },
    "tool": "tool0",
    "work_object": "wobj0"
  }
}
```

**Graph 动态目标配置**

```json
{
  "id": "move_c_from_input",
  "type": "move_c",
  "execution_mode": "per_input",
  "parameters": {
    "resource": "robot",
    "grpc": {
      "endpoint": "127.0.0.1:50061",
      "robot_id": "mock-robot-01",
      "lease_ttl_ms": 3000,
      "lease_renew_ms": 1000,
      "move_timeout_ms": 120000,
      "io_timeout_ms": 1000
    },
    "via": [3, 1, 1, 0, 0, 0],
    "target_from_input": "end_pose",
    "profile": {
      "speed_mm_per_second": 5,
      "blend_mm": 0
    },
    "tool": "tool0",
    "work_object": "wobj0"
  }
}
```

**端口与载荷示例**　`in` 接收一次触发。静态模式直接使用配置中的目标，动态模式读取表中指定的顶层字段。运动成功完成后 `out` 转发原输入。

| 配置方式 | Graph `in` 载荷                           | 成功时 Graph `out` 载荷                   |
| -------- | ------------------------------------------- | ------------------------------------------- |
| 静态     | `{"job":"mock"}`                          | `{"job":"mock"}`                          |
| 动态     | `{"end_pose":[4,0,1,0,0,0],"job":"mock"}` | `{"end_pose":[4,0,1,0,0,0],"job":"mock"}` |

**mock 控制台**

```text
move_c {"via":[3,1,1,0,0,0],"target":[4,0,1,0,0,0],"profile":{"speed_mm_per_second":5}}
wait
```

预期先显示 `STARTED move_c`，完成后由 `wait` 显示 `OK move_c {}`。

### `hold` 暂停运动

运动中请求控制器暂停并检查其状态。EFORT 的硬件暂停适用于运行中的 SDK 单点运动。空闲时会话记录暂停状态，阻止同一会话的后续写入和运动。可与下一节的 `resume` 连续验证空闲会话的暂停和恢复。

| 字段         | 类型   | 必填 | 默认      | 范围及单位                | 用途及条件                                             |
| ------------ | ------ | ---- | --------- | ------------------------- | ------------------------------------------------------ |
| `grpc`     | 对象   | 是   | —        | 至少含非空的 `endpoint` | 连接 robot-manager。[公共字段明细](#公共配置和数据端口) |
| `resource` | 字符串 | 否   | `robot` | 非空                      | 指定进程内共享会话的资源名。                           |

**端口**　`in` 接收触发，无必需载荷字段。暂停处理成功后 `out` 转发原输入。例如 `in` 输入 `{"job":"mock"}`，`out` 输出 `{"job":"mock"}`。

**Graph 配置**

```json
{
  "id": "hold_motion",
  "type": "hold",
  "execution_mode": "per_input",
  "parameters": {
    "resource": "robot",
    "grpc": {
      "endpoint": "127.0.0.1:50061",
      "robot_id": "mock-robot-01",
      "lease_ttl_ms": 3000,
      "lease_renew_ms": 1000,
      "move_timeout_ms": 120000,
      "io_timeout_ms": 1000
    }
  }
}
```

**mock 控制台**

```text
hold {}
```

预期输出为 `OK hold {}`。

### `resume` 恢复运动

空闲会话经 `hold` 暂停后，此节点重新放行后续命令。控制器已暂停时，请求继续原运动。会话须已连接、处于 API 控制且伺服已上电，并且没有急停、报警。Graph 原生生命周期仍持有暂停时，节点返回 `kFailedPrecondition`。原运动的终态由原运动节点报告。

| 字段         | 类型   | 必填 | 默认      | 范围及单位                | 用途及条件                                             |
| ------------ | ------ | ---- | --------- | ------------------------- | ------------------------------------------------------ |
| `grpc`     | 对象   | 是   | —        | 至少含非空的 `endpoint` | 连接 robot-manager。[公共字段明细](#公共配置和数据端口) |
| `resource` | 字符串 | 否   | `robot` | 非空                      | 指定进程内共享会话的资源名。                           |

**端口**　`in` 接收触发，无必需载荷字段。恢复处理成功后 `out` 转发原输入。例如 `in` 输入 `{"job":"mock"}`，`out` 输出 `{"job":"mock"}`。

**Graph 配置**

```json
{
  "id": "resume_motion",
  "type": "resume",
  "execution_mode": "per_input",
  "parameters": {
    "resource": "robot",
    "grpc": {
      "endpoint": "127.0.0.1:50061",
      "robot_id": "mock-robot-01",
      "lease_ttl_ms": 3000,
      "lease_renew_ms": 1000,
      "move_timeout_ms": 120000,
      "io_timeout_ms": 1000
    }
  }
}
```

**mock 控制台**，接上一节 `hold` 执行。

```text
resume {}
```

预期输出为 `OK resume {}`。

### `stop` 停止运动

按指定模式请求停止。如果同一会话有已知的活动运动命令，客户端还要确认它的终态。当前 EFORT V2.8 和仓库 mock 对模式 `1` 返回 `kFailedPrecondition`。mock 示例显式选 `0`，控制台的 JSON 也必须包含 `mode`。正在等待后台运动时可提交 `stop`，随后用 `wait` 收取原运动的结果。

| 字段         | 类型   | 必填 | 默认      | 范围及单位                | 用途及条件                                             |
| ------------ | ------ | ---- | --------- | ------------------------- | ------------------------------------------------------ |
| `mode`     | 整数   | 否   | `1`     | `0`、`1` 或 `2`     | `0` 受控停止，`1` 快速停止，`2` 请求伺服下电。   |
| `grpc`     | 对象   | 是   | —        | 至少含非空的 `endpoint` | 连接 robot-manager。[公共字段明细](#公共配置和数据端口) |
| `resource` | 字符串 | 否   | `robot` | 非空                      | 指定进程内共享会话的资源名。                           |

**端口**　`in` 接收触发，无必需载荷字段。停止处理成功后 `out` 转发原输入。例如 `in` 输入 `{"job":"mock"}`，`out` 输出 `{"job":"mock"}`。

**Graph 配置**

```json
{
  "id": "stop_motion",
  "type": "stop",
  "execution_mode": "per_input",
  "parameters": {
    "resource": "robot",
    "grpc": {
      "endpoint": "127.0.0.1:50061",
      "robot_id": "mock-robot-01",
      "lease_ttl_ms": 3000,
      "lease_renew_ms": 1000,
      "move_timeout_ms": 120000,
      "io_timeout_ms": 1000
    },
    "mode": 0
  }
}
```

**mock 控制台**

```text
stop {"mode":0}
```

预期输出为 `OK stop {}`。

## 完整动态目标工作流

先在测试控制台输入 `quit` 归还控制租约，保持终端 A 的 mock 服务运行，再启动独立 Graph 宿主。

下面的 JSON 使用前文的本地 mock 服务，演示 `read_state.out` → `move_l.in` → `move_l.in`。先读取初始位姿，再移动到 `[2,0,1,0,0,0]`，最后从传递的 `pose` 字段读取初始位姿并返回。静态运动节点会原样转发输入，所以第三个节点仍拿到第一步采集的初始状态。初次启动 mock 时，该字段为 `[0,0,0,0,0,0]`。

此例用于验证 mock 数据流。EFORT 的 `read_state.pose` 使用基坐标系，真机的工件系如果存在偏移，须先将位姿转换到运动请求的工件坐标系。插件路径按在仓库根目录启动宿主填写。

```json
{
  "schema_version": 1,
  "workflow_id": "mock_dynamic_move_l",
  "revision": 1,
  "plugins": [
    "build/linux-efort-release/nodes/robot/read_state/1.0.0/read_state.so",
    "build/linux-efort-release/nodes/robot/move_l/1.0.0/move_l.so"
  ],
  "nodes": [
    {
      "id": "read_start",
      "type": "read_state",
      "execution_mode": "streaming",
      "parameters": {
        "resource": "robot",
        "grpc": {"endpoint": "127.0.0.1:50061", "robot_id": "mock-robot-01", "move_timeout_ms": 120000},
        "samples": 1,
        "interval_ms": 100
      }
    },
    {
      "id": "move_out",
      "type": "move_l",
      "execution_mode": "per_input",
      "parameters": {
        "resource": "robot",
        "grpc": {"endpoint": "127.0.0.1:50061", "robot_id": "mock-robot-01", "move_timeout_ms": 120000},
        "target": [2, 0, 1, 0, 0, 0],
        "tool": "tool0",
        "work_object": "wobj0",
        "profile": {"speed_mm_per_second": 5, "blend_mm": 0}
      }
    },
    {
      "id": "return_to_input",
      "type": "move_l",
      "execution_mode": "per_input",
      "parameters": {
        "resource": "robot",
        "grpc": {"endpoint": "127.0.0.1:50061", "robot_id": "mock-robot-01", "move_timeout_ms": 120000},
        "target_from_input": "pose",
        "tool": "tool0",
        "work_object": "wobj0",
        "profile": {"speed_mm_per_second": 5, "blend_mm": 0}
      }
    }
  ],
  "edges": [
    {"from": {"node": "read_start", "port": "out"}, "to": {"node": "move_out", "port": "in"}},
    {"from": {"node": "move_out", "port": "out"}, "to": {"node": "return_to_input", "port": "in"}}
  ],
  "completion": {
    "op": "all",
    "conditions": [{"kind": "task_verified", "task_ids": ["return_to_input"]}]
  }
}
```

| 工作流字段                                        | 作用                                                                |
| ------------------------------------------------- | ------------------------------------------------------------------- |
| `schema_version`、`workflow_id`、`revision` | Graph 格式版本、工作流标识与修订号。示例使用版本 1。                |
| `plugins`                                       | 宿主需要加载的插件路径。                                            |
| `nodes[].id` / `type`                         | 本工作流内唯一的节点 ID，以及 manifest 定义的节点类型。             |
| `nodes[].execution_mode`                        | 状态源使用 `streaming`，这些单次命令使用 `per_input`。          |
| `nodes[].parameters`                            | 当前 README 各参数表描述的节点配置。                                |
| `edges[].from` / `to`                         | 连接两个节点的输出和输入端口，每个端点都填写 `node` 与 `port`。 |
| `completion.conditions[].task_ids`              | 配合 `kind="task_verified"`，等待指定命令节点成功完成。           |

Graph 宿主把上面的 JSON 文本传给 `GraphLoader::LoadJson`，取得 `GraphSpec` 后创建并运行工作流。下面的 `json_text` 是该 JSON 字符串。示例给宿主 250 秒的等待时间，以容纳两次各有 120 秒上限的运动。

```cpp
#include <chrono>
#include <stdexcept>
#include <string>
#include "graph/model/graph_loader.h"
#include "graph/runtime/workflow_runtime.h"

void RunWorkflow(const std::string& json_text) {
  auto spec = graph::GraphLoader{}.LoadJson(json_text);
  if (!spec.ok()) throw std::runtime_error(spec.status().Message());
  graph::GraphController controller;
  auto created = controller.Create(spec.value());
  if (!created.ok()) throw std::runtime_error(created.status().Message());
  auto workflow = created.value();
  auto status = workflow->Start();
  if (!status.IsOk()) throw std::runtime_error(status.Message());
  status = workflow->Wait(std::chrono::steady_clock::now() + std::chrono::seconds(250));
  const auto stopped = workflow->Stop(status.IsOk() ? graph::StopReason::kCompleted
                                                   : graph::StopReason::kFailure);
  if (!status.IsOk()) throw std::runtime_error(status.Message());
  if (!stopped.IsOk()) throw std::runtime_error(stopped.Message());
}
```

宿主目标链接 `Graph::Core`。该工作流的完成状态是 `kCompleted`。末节点 `out` 携带最初的 `robot.RobotSnapshot`，其中 `pose` 为初始位姿，其他字段也是当时的观测值。需要运动后的最新反馈时，再读取一帧 `read_state`。

## 运动中由宿主暂停、恢复或停止

[运动控制工作流](../examples/graph_motion_control.json) 使用本地 mock。宿主从仓库根目录加载 JSON，调用 `Start()` 后，由四个按钮分别向对应节点的 `in` 发送一帧。四个节点共享机器人会话，`edges` 为空。如果把 `hold` 接在 `move_l.out` 后面，暂停请求要等到运动成功结束才会发出。工作流的 `Pause()` 也会等待正在执行的同步回调，因此运动中的设备暂停由独立的 `hold` 节点执行。

| 按钮 | 节点 ID / 类型 | 触发时机与结果 |
| --- | --- | --- |
| 开始运动 | `move` / `move_l` | 从当前位置向配置中的直线终点运动。 |
| 暂停 | `pause` / `hold` | 观察到运动开始后触发。暂停成功后，原运动仍在等待。 |
| 继续 | `continue` / `resume` | 暂停成功后触发，控制器继续执行原运动。原运动的超时仍从提交时计起。 |
| 停止 | `halt` / `stop` | 用 `"mode": 0` 受控停止当前运动。要再次移动，需要提交新的运动命令。 |

例如暂停按钮调用 `TriggerRobotNode(*workflow, "pause")`。函数先推送空对象作为触发，再发送 EOS，让节点在处理完这一帧后结束。返回 `kAccepted` 表示输入已入队。要确认暂停成功，可订阅 `node/state`，等待节点 `pause` 报告 `completed`，再允许用户继续。宿主可在另一线程调用 `workflow->Wait(...)`，让界面线程继续接收按钮事件。

```cpp
#include <chrono>
#include <string>
#include <utility>
#include "graph/runtime/workflow_runtime.h"

graph::PushResult TriggerRobotNode(graph::WorkflowInstance& workflow,
                                   const std::string& node_id) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  graph::Buffer frame;
  frame.type_id = "robot.trigger";
  frame.payload = graph::ParameterValue(graph::ParameterMap{});
  auto pushed = workflow.PushBuffer(node_id, "in", graph::MakeBuffer(std::move(frame)), deadline);
  if (pushed.disposition != graph::PushDisposition::kAccepted) return pushed;

  graph::Event eos;
  eos.type = graph::EventType::kEos;
  return workflow.SendEvent(node_id, "in", eos, deadline);
}
```

正常运行时，工作流等待 `move` 成功到位。中途受控停止会结束原运动，原运动报告取消时，工作流进入 `kAborted`。每个节点实例每轮最多触发一次，这个示例支持一轮暂停和继续。真机运行时，连接信息和目标位姿须对应实际工位及已验证的示教路径。[真机运动前准备](../docs/testing_zh.md)

## 常见参数错误与定位

| 现象或错误                                                                                                               | 检查项                                                                                                 |
| ------------------------------------------------------------------------------------------------------------------------ | ------------------------------------------------------------------------------------------------------ |
| `node type does not support requested execution mode`                                                                  | 工作流中的机器人命令节点显式设置 `execution_mode: "per_input"`，状态源设置 `"streaming"`。         |
| `task received more than one activation`                                                                               | 检查上游输出帧数。单个命令节点每次工作流运行只接收一次数据触发。                                       |
| `params: expected exactly one alternative` / `exactly one target or target_from_input is required`                   | 运动节点配置必须且只能提供一种目标来源。                                                               |
| `missing input target field`                                                                                           | 动态输入须为对象且含指定的顶层字段。核对上游输出、字段拼写和 `edges`。                               |
| `params.target: invalid array length` / `params.via: invalid array length` / `Cartesian target must have 6 values` | MoveL 终点、MoveC 经由点和终点各需六项，依次为 XYZ 与 ABC。                                            |
| `params.profile: unknown ...` / `expected integer` / `out of range`                                                | 按对应参数表核对字段名、JSON 类型及数值范围。                                                          |
| `params.profile.blend: unsupported value` / `params.profile.blend_mm: unsupported value`                             | 点位节点的过渡值填 `0`。                                                                             |
| `expected an object with node parameters; connection is fixed`                                                         | 控制台每行 JSON 只填节点专有参数。地址、机器人 ID 和运动超时使用启动参数。                             |
| `PENDING`                                                                                                              | 后台任务仍在等待结果。再次输入 `wait` 收取结果，命令总期限继续计时。                                 |
| `motion is disabled` / `motion requires verified limits`                                                             | 核对 robot-manager 实际加载的 YAML 中运动许可、轴数和限位。                                            |
| `linear target or profile is invalid`                                                                                  | 核对工件名、坐标单位、工作空间范围和工位速度上限。                                                     |
| `robot call timed out; motion stop failed`                                                                             | 运动等待与停止确认均超时，分别检查 `grpc.move_timeout_ms`、`grpc.io_timeout_ms` 和服务端命令状态。 |

## 会话生命周期

会话由插件内部管理。

| 时机                                | 插件行为                                                          |
| ----------------------------------- | ----------------------------------------------------------------- |
| 首个节点 `Prepare()`              | 申请租约并启动续租，随后取得 API 控制权、请求伺服上电             |
| 后续节点 `Prepare()`              | 相同 `resource + grpc.endpoint` 复用会话，各自持有一个引用      |
| 原生节点 `Pause()` / `Resume()` | 首个暂停调用 Hold，所有暂停节点恢复后调用 Resume                  |
| 运动回调取消、超时或等待结果失败    | 插件使用独立的清理超时请求受控停止，再返回错误                    |
| 节点 `Stop()` 或析构              | 释放本节点引用，最后一个引用释放时停止设备、释放 API 控制权和租约 |

共享范围为同一进程。相同资源名和端点的节点共享控制权及暂停状态，包括不同工作流中的节点；它们必须使用一致的 `robot_id` 和租约参数。不同资源名分别申请租约，同一机器人已被占用时，服务端会拒绝新的持有人。同一会话内的运动按顺序执行，取消运动的停止清理完成前不会放行下一条运动。无法确认停止时会阻止新的写入和运动；已知命令 ID 时可以通过显式停止再次清理，提交回复丢失、命令 ID 不确定时则必须释放该会话后重新初始化。

当前 Graph 在同步节点回调结束后才调用该节点的 `Pause()`，因此运行中的运动不能保证在点击暂停时立即 Hold；无限采样的 `read_state` 同样受此限制。插件只能响应 Graph 已有的生命周期和取消信号。显式 `hold`、`resume`、`stop` 节点仍可执行设备控制；原生节点暂停尚未解除时，显式 `resume` 会返回错误，`stop` 可以停止设备但不会解除暂停。运动的取消清理不受已经取消的回调令牌限制，失败会返回错误。

正常结束沿用工作流 `Stop(kCompleted)`。初始化中途失败时，Graph 可能不调用尚未启动节点的 `Stop()`；这些节点会在工作流对象销毁时释放租约。保留已准备的工作流对象也会保留相应会话，废弃或失败的工作流应按原有生命周期销毁。

## 源码目录

| 插件包内路径                                 | 用途                                                                        |
| -------------------------------------------- | --------------------------------------------------------------------------- |
| `<name>/`                                  | 单个节点的 CMake 目标、manifest 和专有实现，如 `move_j/`、`read_state/` |
| `robot_runtime/`                           | 节点内部共享会话、租约生命周期及暂停计数                                    |
| `robot_runtime/client/`                    | runtime 和节点共用的 gRPC 客户端                                            |
| `robot_runtime/sdk/`                       | 插件内部的会话句柄、节点参数校验和执行辅助代码                              |
| `robot_runtime/tests/`                     | 使用 mock 服务的插件联调测试                                                |
| `RobotPlugins.cmake`、`robot_node.cc.in` | 节点构建规则和入口模板                                                      |

## Mock 联调

将 `ROBOT_PLUGIN_TEST_SERVER` 设为已启用 mock 驱动和 gRPC 的 `robot-manager` 可执行文件路径。测试使用 Python 3 启动临时服务，通过本机回环地址调用 gRPC，验证插件加载和节点执行。

```sh
cmake -S plugins -B build/robot-nodes \
  -DROBOT_PLUGIN_TEST_SERVER=/path/to/mock-grpc/robot-manager
cmake --build build/robot-nodes -j2
ctest --test-dir build/robot-nodes --output-on-failure
```
