# graph 框架与代码指南

`graph` 是一个面向 C++17 的工作流图运行时。它负责把一组有依赖关系的节点组织成可校验、可启动和可停止的工作流，并提供数据流、状态和插件基础设施。

本文是使用指南；分层架构、模块内部设计、并发模型与状态机等详细内容见
[框架详细设计](framework-design.md)。

## 1. 一次运行是怎样工作的

一个 `GraphSpec` 描述静态拓扑：节点（`NodeSpec`）、统一的 `EdgeSpec` 和完成条件。`GraphLoader` 先校验它，再由 `GraphController` 创建 `WorkflowInstance`。实例保存一次运行的状态，调用 `Start()` 后进入运行态，结束时调用 `Stop()`。

数据与流事件沿同一 `Edge` 经过有界 `Queue` 顺序传递。`QueueItem` 只保存端口和
边的路由信息，载荷严格区分 `Buffer` 与 `Event`。节点入口按 GStreamer 语义拆分
为 `HandleData(Buffer)` 和 `HandleEvent(Event)`；与 GStreamer 一样，只有数据
通路回调是必须实现的，流事件（含 EOS）的传播默认由框架负责。

```text
GraphSpec --Load/Validate--> GraphController --Create--> WorkflowInstance
                                               |
                          WorkflowRuntime + NodeRunner + Scheduler
                                               |
                         NodeRegistry / PluginLoader / JSON
```

## 2. 代码布局

| 目录               | 用途                                                                                    |
| ------------------ | --------------------------------------------------------------------------------------- |
| `include/graph/` | 分层公共 API；`plugin/abi/plugin_api.h` 是跨编译器的纯 C ABI                          |
| `src/`           | 核心实现：Queue、图校验、调度器、插件和 JSON                                            |
| `tests/`         | smoke test，验证图校验和 Queue 基本行为                                                 |
| `examples/`      | 可直接编译的使用示例                                                                    |
| `docs/`          | 设计说明与使用文档：`framework-guide.md`（本文）、`framework-design.md`（详细设计） |

核心库目标名是 `graph_core`，只依赖 C++17 标准库（JSON 示例使用 nlohmann/json）。

## 3. 关键抽象

### GraphSpec 与校验

`ValidateGraphSpec` 会检查 schema/workflow ID、节点 ID 唯一性、依赖节点存在性、依赖环、边引用和完成条件。`GraphLoader` 同时提供 `LoadJson`、`LoadJsonFile`、`Serialize` 和 `SaveFile`，负责 pipeline JSON 与 `GraphSpec` 的双向转换以及最终校验。

### Node 生命周期

节点接口包含 `Configure → Prepare → Start → HandleData/HandleEvent → Pause/Resume → Stop`，但只有 `HandleData` 是必须实现的：它定义节点对输入
Buffer 的处理。其余回调都有框架默认实现，按需覆写即可——`NodeRunner` 已经
负责暂停时阻塞运行循环、通过 cancellation token 取消、防止重复 Stop 等框架
职责。`OutputEmitter::Push` 发送业务数据，`SendEvent` 发送 EOS 等流控制
事件；`Complete` 和 `Fail` 只是对应 EOS/错误事件的便捷封装。

### 节点自省（gst-inspect 风格）

`NodeDescriptor` 是节点类型的自省元数据：描述文本、支持的执行模式、端口
模板（方向 + caps）、参数表（`ParameterSpec`：名称、取值种类、是否必需、
默认值、说明）、并发与暂停能力。注册类型时建议把 descriptor 填全，
`NodeRegistry::Describe(type)` 查询单个类型，`ListTypes()` 列出全部。
`graph_inspect` 工具把这些渲染为 gst-inspect 风格的可读输出：

```bash
./build/examples/graph_inspect                  # 列出插件提供的全部类型
./build/examples/graph_inspect demo.cpp.hello   # 查看单个类型详情
./build/examples/graph_inspect demo.echo \
  ./build/examples/libgraph_c_abi_plugin.so     # 显式加载插件再查看
```

`graph_inspect` 自身是一个宿主进程，会先扫描 `GRAPH_PLUGIN_PATH` 环境变量
（冒号分隔的目录或文件，语义对齐 `GST_PLUGIN_PATH`）和可执行文件同目录下的
`*.so` 插件（发现失败则忽略），再加载显式传入的插件（加载失败则报错）。
注意 `NodeRegistry` 是进程
内的：宿主在自己的进程里注册的内置类型只对宿主可见；`graph_inspect` 枚举
的是通过插件注册的类型。

### Queue 与背压

`Queue(capacity, policy)` 是线程安全的有界队列。可选策略有：

- `kBlock`：队列满时等待，直到截止时间或取消；
- `kDropNewest`、`kDropOldest`、`kLatest`：丢弃数据并累计 `DroppedCount()`；
- `kFail`：队列满时返回 `kResourceExhausted`。

EOS 传播由框架负责：当节点的全部已连接输入都收到 EOS 且节点没有自行发出过
终结事件时，`NodeRunner` 会把 EOS 广播到该节点的所有输出端口。节点也可以
通过 `OutputEmitter::Complete(port)` 自行发送；处理失败由节点返回非 OK
Status，运行时据此发布 Error Message。EOS 是流事件，不是错误码。

### Status 与 StatusOr

公共 API 用 `Status` 表示成功或失败，用 `StatusOr<T>` 表示“成功且有值”。读取 `value()` 前必须检查 `ok()`。失败还带有 `FailureClass`，可区分可重试、未知结果和安全关键错误。

### 状态与运行设施

- `NodeRegistry` / `PluginLoader`：注册节点类型并从 `.so` 加载插件。
- `WorkflowRuntime` / `NodeRunner`：根据 GraphSpec 创建节点、Queue 并驱动生命周期和 Edge。
- `Scheduler`：线程池执行节点和边任务，支持取消、关闭和 `Wait(deadline)`。
- `MessageBus`：异步发布 graph/node 状态、错误和 EOS 等带外消息。

## 4. 最小示例

完整 Runtime 示例位于 [`examples/runtime/main.cc`](../examples/runtime/main.cc)。它注册节点类型，构造并启动由框架 Runtime 执行的工作流，然后发送数据、EOS 并等待完成。

```cpp
GraphSpec spec;
spec.schema_version = 1;
spec.workflow_id = "hello-workflow";
spec.completion.conditions.push_back(
    CompletionCondition{CompletionKind::kExplicit, {}, {}, "done"});

NodeSpec source{"source", "example.source"};
NodeSpec process{"process", "example.process"};
process.dependencies.push_back(
    DependencySpec{"source", DependencyCondition::kCompleted});
spec.nodes = {source, process};

auto loaded = GraphLoader().Load(spec);
if (!loaded.ok()) return 1;
auto workflow = GraphController().Create(std::move(loaded).value());
if (!workflow.ok() || !workflow.value()->Start().IsOk()) return 1;

Buffer buffer;
buffer.type_id = "text/plain";
buffer.payload = std::string("hello graph");
workflow.value()->PushBuffer(
    "source", "in", MakeBuffer(std::move(buffer)), deadline);
Event eos;
eos.type = EventType::kEos;
workflow.value()->SendEvent("source", "in", eos, deadline);
```

构建并运行：

```bash
cmake -S . -B build
cmake --build build -j
./build/examples/graph_runtime_example
ctest --test-dir build --output-on-failure
```

预期输出为一行 `hello graph`，随后一行 `end of stream`。

## 5. JSON 模型示例

[`examples/model/main.cc`](../examples/model/main.cc)
展示了 GraphSpec 与 JSON 的完整转换：

1. `GraphLoader::LoadJsonFile` 读取并严格校验配置；
2. `GraphLoader::Serialize` 输出完整 GraphSpec；
3. `GraphLoader::SaveFile` 保存 round-trip 后的 JSON。

示例配置文件是 [`examples/model/pipeline.json`](../examples/model/pipeline.json)：

```bash
./build/examples/graph_model_example examples/model/pipeline.json /tmp/pipeline.out.json
```

预期输出：

```text
输出序列化后的 JSON，并在 `/tmp/pipeline.out.json` 写入文件。
```

## 6. 节点注册和 .so 插件

`NodeRegistry` 是框架公共注册表：

```cpp
graph::NodeRegistry registry;
registry.Register("my.node", [] { return std::make_unique<MyNode>(); });
auto node = registry.Create("my.node");
```

`PluginLoader loader(registry); loader.Load("libmy_nodes.so");` 会通过
`graph_plugin_init_v1` 加载共享库，并将插件通过
`graph_host_api_v1::register_node`
注册的类型放入同一个 registry；`Unload` 会先调用插件 shutdown、注销类型，再
关闭共享库。插件应只依赖 `include/graph/plugin/abi/plugin_api.h`，不要把另一份
`graph_core` 静态库链接进 `.so`。ABI 节点使用版本化
`graph_buffer_view_v1` 与 `graph_event_view_v1`；metadata 和 event fields 使用
JSON，而 payload 按 UTF-8、bytes 或 Parameter JSON 明确标记。

### 独立开发和加载 `.so`

插件可以完全脱离主工程单独编译，只依赖 ABI 头文件：

```bash
cmake -S examples/plugins/c_abi -B /tmp/graph-echo-build \
  -DGRAPH_INCLUDE_DIR=$PWD/include
cmake --build /tmp/graph-echo-build
cmake --build build --target graph_c_abi_example
./build/examples/graph_c_abi_example \
  /tmp/graph-echo-build/libgraph_c_abi_plugin.so
```

插件入口导出 `graph_plugin_init_v1`。入口通过
`host->register_node(host, type_name, &descriptor, &vtable, plugin_context)` 注册类型；v1 的
vtable 包含完整 lifecycle。插件工程
只包含 [`include/graph/plugin/abi/plugin_api.h`](../include/graph/plugin/abi/plugin_api.h)，
不要链接 `graph_core`，这样宿主和插件之间不会出现两份运行时状态。可直接参考
[`examples/plugins/c_abi/plugin.cc`](../examples/plugins/c_abi/plugin.cc)。

宿主加载成功后，类型会进入传入的 `NodeRegistry`，可以像内置节点一样调用
`registry.Create("demo.echo")`。卸载前必须销毁所有该插件创建的 Node；
`PluginLoader::Unload` 会注销类型、调用插件 shutdown，然后 `dlclose`。

框架同时提供同 ABI 的 C++ SDK：插件包含 `graph/plugin/plugin_sdk.h`，导出
`graph_cpp_plugin_register(NodeRegistry&)`，即可直接注册继承自 `Node` 的实现；
只有 `HandleData` 必须实现，其余生命周期回调均有默认实现、按需覆写。宿主调用
`PluginLoader::LoadCpp(path)`。这条路径功能最完整，但要求宿主和插件使用匹配的
编译器、标准库和 C++ ABI；需要稳定 ABI 时使用完整的 v1 C ABI。

v1 C ABI 的节点 vtable 已覆盖完整生命周期：`create → configure → prepare → start → chain(buffer)/event(event) → pause/resume → stop → destroy`。descriptor
v1 同时携带自省元数据：`description` 与参数表 `graph_parameter_descriptor_v1`
（名称、JSON 编码的默认值、`GRAPH_PARAMETER_*` 取值种类、是否必需），宿主会
把它们映射进 `NodeDescriptor` 供 `graph_inspect` 展示。配置使用
`graph_blob_view`，Buffer/Event 使用只读 view。插件若需在回调后保留输入必须复制，
输出通过 `graph_emit_buffer_fn` / `graph_send_event_fn` 同步回调。

完整 C++ SDK demo 位于 [`examples/plugins/cpp_sdk/plugin.cc`](../examples/plugins/cpp_sdk/plugin.cc)，
宿主位于 [`examples/plugins/cpp_sdk/host.cc`](../examples/plugins/cpp_sdk/host.cc)：

```bash
cmake -S examples/plugins/cpp_sdk -B /tmp/graph-cpp-plugin-build \
  -DGRAPH_INCLUDE_DIR=$PWD/include -DGRAPH_SOURCE_DIR=$PWD
cmake --build /tmp/graph-cpp-plugin-build
./build/examples/graph_cpp_sdk_example \
  /tmp/graph-cpp-plugin-build/libgraph_cpp_sdk_plugin.so
```

该命令会打印 Configure、Prepare、Start、HandleData、HandleEvent、Pause、Resume、Stop 的完整
调用顺序。

## 7. 编写节点和插件时的建议

节点不要直接访问其他节点或 Queue 的内部队列；通过端口和 `OutputEmitter` 通信。异步回调不要保存 `NodeContext`、`string_view` 等短生命周期引用。涉及设备或外部副作用的实现放入插件，并为操作提供幂等键、验证和恢复策略。纯 C ABI 插件使用 `include/graph/plugin/abi/plugin_api.h` 的 opaque handle、宿主分配器和显式 ABI 版本。

当前仓库提供可运行的 WorkflowRuntime、NodeRunner、线程池 Scheduler、异步
MessageBus 以及 v1 C ABI JSON 事件 codec。生产集成时仍应根据业务需要扩展持久化
消息、分布式调度和更严格的恢复策略。
