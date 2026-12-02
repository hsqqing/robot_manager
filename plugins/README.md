# Graph 机器人节点插件

Graph 宿主按节点加载插件。Linux 自动加载节点依赖的 `librobot_runtime.so` 和 `librobot_client.so`，首次 `Prepare()` 创建机器人会话和控制租约。插件通过 `robot.v1.RobotControlService` 访问机器人服务，服务端与插件共享同一份[协议定义](../api/proto/robot/v1/)。

发布时用同一版本的协议构建并部署服务端和完整节点包。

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

例如 `move_l` 节点的参数如下。

```json
{
  "resource": "robot",
  "grpc": {
    "endpoint": "127.0.0.1:50051",
    "robot_id": "mock-robot-01"
  },
  "target": [100, 0, 300, 0, 0, 0],
  "profile": {"speed_mm_per_second": 100, "blend_mm": 0}
}
```

`grpc.robot_id` 对应服务端配置中的 `robot.id`，省略时取 `resource`；`resource` 默认是 `robot`。租约参数和 RPC 超时参数见[客户端说明](robot_runtime/client/README.md)。

## 会话生命周期

会话由插件内部管理。

| 时机 | 插件行为 |
| --- | --- |
| 首个节点 `Prepare()` | 申请租约、取得 API 控制权、请求伺服上电并启动续租 |
| 后续节点 `Prepare()` | 相同 `resource + grpc.endpoint` 复用会话，各自持有一个引用 |
| 原生节点 `Pause()` / `Resume()` | 首个暂停调用 Hold，所有暂停节点恢复后调用 Resume |
| 运动回调取消、超时或等待结果失败 | 插件使用独立的清理超时请求受控停止，再返回错误 |
| 节点 `Stop()` 或析构 | 释放本节点引用，最后一个引用释放时停止设备、释放 API 控制权和租约 |

共享范围为同一进程。相同资源名和端点的节点共享控制权及暂停状态，包括不同工作流中的节点；它们必须使用一致的 `robot_id` 和租约参数。不同资源名分别申请租约，同一机器人已被占用时，服务端会拒绝新的持有人。同一会话内的运动按顺序执行，取消运动的停止清理完成前不会放行下一条运动。无法确认停止时会阻止新的写入和运动；已知命令 ID 时可以通过显式停止再次清理，提交回复丢失、命令 ID 不确定时则必须释放该会话后重新初始化。

当前 Graph 在同步节点回调结束后才调用该节点的 `Pause()`，因此运行中的运动不能保证在点击暂停时立即 Hold；无限采样的 `read_state` 同样受此限制。插件只能响应 Graph 已有的生命周期和取消信号。显式 `hold`、`resume`、`stop` 节点仍可执行设备控制；原生节点暂停尚未解除时，显式 `resume` 会返回错误，`stop` 可以停止设备但不会解除暂停。运动的取消清理不受已经取消的回调令牌限制，失败会返回错误。

正常结束沿用工作流 `Stop(kCompleted)`。初始化中途失败时，Graph 可能不调用尚未启动节点的 `Stop()`；这些节点会在工作流对象销毁时释放租约。保留已准备的工作流对象也会保留相应会话，废弃或失败的工作流应按原有生命周期销毁。

## 源码目录

| 插件包内路径 | 用途 |
| --- | --- |
| `<name>/` | 单个节点的 CMake 目标、manifest 和专有实现，如 `move_j/`、`read_state/` |
| `robot_runtime/` | 节点内部共享会话、租约生命周期及暂停计数 |
| `robot_runtime/client/` | runtime 和节点共用的 gRPC 客户端 |
| `robot_runtime/sdk/` | 插件内部的会话句柄、节点参数校验和执行辅助代码 |
| `robot_runtime/tests/` | 使用 mock 服务的插件联调测试 |
| `RobotPlugins.cmake`、`robot_node.cc.in` | 节点构建规则和入口模板 |

## Mock 联调

将 `ROBOT_PLUGIN_TEST_SERVER` 设为已启用 mock 驱动和 gRPC 的 `robot-manager` 可执行文件路径。测试使用 Python 3 启动临时服务，通过本机回环地址调用 gRPC，验证插件加载和节点执行。

```sh
cmake -S plugins -B build/robot-nodes \
  -DROBOT_PLUGIN_TEST_SERVER=/path/to/mock-grpc/robot-manager
cmake --build build/robot-nodes -j2
ctest --test-dir build/robot-nodes --output-on-failure
```
