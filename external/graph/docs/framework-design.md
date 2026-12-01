# graph 框架详细设计

本文是 `graph` 框架的详细设计文档，描述分层架构、目录结构、各模块的职责与关键数据结构、端到端工作流程、并发模型、状态机和设计权衡。使用方式与快速上手请阅读
[框架与代码指南](framework-guide.md)；本文关注"为什么这样设计"和"内部如何运转"。

## 1. 设计目标与原则

`graph` 是一个面向 C++17 的工作流图运行时：把一组有依赖关系的节点组织成可校验、可启动、可暂停和可停止的工作流，并提供数据流、流事件、可观测性和插件基础设施。

设计遵循以下原则：

1. **数据面与控制面分离**。业务数据（`Buffer`）和流控制事件（`Event`）沿图中的 `Edge` 有界队列顺序传递、参与背压；可观测性与应用通知（`Message`）走 `MessageBus`，永不进入节点输入队列、永不参与背压。
2. **GStreamer 式的使用契约**。派生 `Node` 只必须实现数据通路回调 `HandleData`，其余生命周期回调（`Configure/Prepare/Start/HandleEvent/Pause/Resume/Stop`）全部带框架默认实现，可覆写但不必须；流事件（含 EOS）的传播默认由框架负责。
3. **框架承担生命周期**。暂停时阻塞运行循环、通过 cancellation token 取消、防止重复 Stop、EOS 记账与传播、完成条件评估，全部由 `NodeRunner`/`WorkflowInstance` 完成，节点只做业务。
4. **一切失败皆 `Status`**。公共 API 不抛异常、不返回裸错误码；`StatusOr<T>` 表达"成功且有值"，`FailureClass` 区分可重试、安全关键等失败类别。
5. **核心库零第三方依赖**。`graph_core` 只依赖 C++17 标准库与 pthread/dl；JSON 只在示例和 JSON codec 边界使用 header-only 的 nlohmann/json。

## 2. 总体架构

```text
                    GraphSpec (JSON / C++)
                             |
                    ValidateGraphSpec
                             |
                     GraphController --Create--> WorkflowInstance
                                                     |
        +--------------------------------------------+------------------+
        |                        |                   |                  |
  NodeRegistry/PluginLoader  Scheduler        NodeRunner (每节点)   MessageBus
  (类型工厂与插件)          (线程池)          (生命周期+Run循环)   (带外消息)
        |                        |                   |                  |
        +----------- Node 实例 --+---- Edge Queue ---+------------------+
                    (用户业务)      (有界/背压)
```

层次与依赖方向（上层依赖下层，禁止反向）：

| 层       | 命名空间前缀                                            | 职责                                                            |
| -------- | ------------------------------------------------------- | --------------------------------------------------------------- |
| 公共基元 | `graph::common`（头文件在 `include/graph/common/`） | `Status`/`StatusOr`、`Deadline`、`CancellationToken`    |
| 数据模型 | `include/graph/model/`                                | 参数、Buffer、Event、图拓扑定义与校验、JSON 序列化              |
| 传输     | `include/graph/transport/`                            | `Message`、`MessageBus` 发布订阅                            |
| 运行时   | `include/graph/runtime/`、`src/`                    | Queue、Scheduler、NodeRunner、WorkflowInstance、GraphController |
| 插件     | `include/graph/plugin/`                               | NodeRegistry、C ABI、C++ SDK、PluginLoader                      |

## 3. 目录结构

```Shell
graph_update/
├── CMakeLists.txt                  # graph_core 静态库、全部测试与示例目标
├── README.md
├── docs/
│   ├── framework-design.md         # 本文：详细设计
│   └── framework-guide.md          # 使用指南与代码约定
├── include/graph/                  # 分层公共 API（对外唯一头文件入口）
│   ├── common/
│   │   ├── status.h                # StatusCode(18 项)、FailureClass、Status
│   │   ├── status_or.h             # StatusOr<T> / StatusOr<void>
│   │   └── deadline.h              # Deadline = steady_clock::time_point
│   ├── model/
│   │   ├── parameter.h             # ParameterValue 变体、ParameterMap
│   │   ├── buffer.h                # PortId/EdgeId、Buffer、MakeBuffer
│   │   ├── event.h                 # EventType、Event、IsTerminalEvent
│   │   ├── edge.h                  # Caps、PortRef、QueueSpec、EdgeSpec
│   │   ├── graph_spec.h            # NodeSpec/NodeDescriptor/ParameterSpec/
│   │   │                           # CompletionPolicy、ValidateGraphSpec
│   │   └── graph_loader.h          # pipeline JSON 双向转换
│   ├── transport/
│   │   ├── message.h               # MessageType、Message
│   │   └── message_bus.h           # MessageBus、Subscription
│   ├── runtime/
│   │   ├── queue.h                 # QueueItem、CancellationToken、Queue
│   │   ├── node_runner.h           # NodeContext、OutputEmitter、Node、NodeRunner
│   │   ├── scheduler.h             # OperationHandle、Scheduler
│   │   ├── workflow_runtime.h      # WorkflowState、WorkflowInstance、GraphController
│   │   └── runtime_context.h       # RuntimeContext（NodeContext 实现）
│   └── plugin/
│       ├── node_registry.h         # NodeRegistry（类型工厂 + 自省）
│       ├── plugin_loader.h         # PluginLoader（C ABI / C++ SDK 加载）
│       ├── plugin_sdk.h            # C++ SDK 导出宏
│       └── abi/plugin_api.h        # 纯 C ABI v1（跨编译器插件边界）
├── src/                            # graph_core 实现
│   ├── queue.cc                    # 有界队列与背压策略
│   ├── node_runner.cc              # 节点生命周期驱动、Run 循环、EOS 传播
│   ├── graph_spec.cc               # 图校验
│   ├── graph_loader.cc             # JSON <-> GraphSpec
│   ├── workflow_runtime.cc         # WorkflowInstance / GraphController
│   ├── scheduler.cc                # 线程池
│   ├── node_registry.cc            # 注册表、OwnedNode 租约包装
│   ├── plugin_loader.cc            # dlopen、ABI 映射（AbiNode 适配器）
│   └── message_bus.cc              # 发布订阅
├── tests/                          # smoke test（graph_add_test 目标）
│   ├── common/  model/  transport/  runtime/  plugin/  integration/
│   └── support/test.h              # 轻量断言框架
└── examples/
    ├── model/                      # GraphSpec/JSON 读写（含 pipeline.json）
    ├── runtime/                    # 运行时闭环：注册→建图→推数据→EOS→完成
    ├── queue/  scheduler/  message_bus/   # 单模块演示
    ├── inspect/                    # graph_inspect：gst-inspect 风格自省工具
    └── plugins/
        ├── c_abi/                  # 纯 C ABI 插件 + 宿主
        └── cpp_sdk/                # C++ SDK 插件 + 宿主
```

CMake 目标：核心库 `graph_core`（静态库，`-Wall -Wextra -Wpedantic`）；测试
`graph_test_*`（9 个，含 `graph_test_plugin_loader` 依赖 `graph_test_echo_plugin`
共享库）；示例 `graph_*_example`、插件 `graph_c_abi_plugin`/`graph_cpp_sdk_plugin`、
自省工具 `graph_inspect`。

## 4. 公共基元（common）

### 4.1 Status / StatusCode / FailureClass

- `StatusCode` 是 18 个稳定整数码（`kOk=0` … `kClosed=17`），与 C ABI 的
  `GRAPH_STATUS_*` 一一对应，保证跨 ABI 语义一致。
- `Status` 携带 code、`FailureClass`、message 与 `details`（键值对）。`Status::Error`
  传入 `kOk` 会被归一化为 Ok，杜绝"成功态携带错误信息"。
- `FailureClass`：`kRetryable`（可重试，如超时）、`kNonRetryable`、
  `kUnknownOutcome`（结果未知，如进程崩溃后的操作）、`kSafetyCritical`。它决定
  上层恢复策略，而不只是错误码的重复。

```cpp
// 典型构造：码 + 可读信息 + 失败类别（摘自 src/scheduler.cc）
return Status::Error(StatusCode::kDeadlineExceeded,
                     "operation wait deadline",
                     FailureClass::kRetryable);
```

### 4.2 StatusOr

`StatusOr<T>` 内部用 `std::optional<T>` + `Status`，`[[nodiscard]]` 强制检查。
`value()` 在 Release 下是 assert，因此**必须先判 `ok()` 再取值**。`StatusOr<void>`
退化为纯 Status。构造时传入"OK 但无值"的 Status 会被改写为 `kInternal` 错误。

```cpp
// 标准用法：先判 ok，再取值（摘自 src/workflow_runtime.cc Build）
auto node = registry_->Create(node_spec.type_name);
if (!node.ok()) return node.status();
auto instance = std::move(node).value();
```

### 4.3 Deadline 与 CancellationToken

- `Deadline` 即 `std::chrono::steady_clock::time_point`，所有带超时的 API 统一
  接收绝对截止时间，避免"调用链每层重算相对超时"的漂移。
- `CancellationToken` 是共享状态句柄：`Cancel()` 置位原子标志并触发已注册回调；
  `Queue` 是其友元，用它唤醒阻塞中的读写者。框架中有三层 token 协同（见 §9）。

```cpp
// 共享状态 + 原子标志 + 回调注册表（摘自 include/graph/runtime/queue.h）
struct State {
  std::atomic<bool> cancelled{false};
  std::unordered_map<std::uint64_t, std::shared_ptr<CallbackSlot>> callbacks;
};
void Cancel() noexcept;             // 置位并触发全部已注册回调
bool IsCancelled() const noexcept;  // 阻塞点前后轮询
```

## 5. 数据模型（model）

### 5.1 标识与参数

- `PortId`（`uint32`）是进程内数值端口；`kInvalidPortId = 0` 保留，在
  `EmitEvent` 语义中表示"本节点的所有输出端口"（广播）。`EdgeId`/`ProducerId`
  为 `uint64`。
- `ParameterValue` 是 `std::variant<nullptr_t, bool, int64, double, string, Bytes, ParameterArray, ParameterObject>` 的封装；`ParameterMap` 即
  `map<string, ParameterValue>`。节点参数、Buffer metadata、Event fields、
  Message attributes 全部复用同一表示，JSON 映射规则也只有一套
  （`$bytes` 键编码字节数组）。

### 5.2 Buffer 与 Event

- `Buffer` 是引用计数的**不可变**业务数据（`BufferPtr = shared_ptr<const Buffer>`，
  `MakeBuffer` 构造）。携带 `type_id`、schema 版本、stream/trace id、时间戳、
  `metadata` 和类型擦除的 `payload`（`std::any`）。路由信息（端口、边）不属于
  Buffer，属于 `QueueItem`——同一个 Buffer 可以 fan-out 到多条边而无需复制。
- `Event` 表示带内流控制：`EventType` 枚举（`kEos/kFlushStart/kFlushStop/kCaps/ kSegment/kSeek/kTag/kStreamStart/kCustom`）+ stream/sequence/timestamp +
  fields。`IsTerminalEvent` 当前只认 `kEos`。事件沿边与数据同序传递，这是
  "流语义"的核心：EOS 是流事件而不是错误码。

```cpp
// 路由信息不属于 Buffer，属于 QueueItem（摘自 include/graph/model/buffer.h）
struct Buffer {
  std::string   type_id;
  std::uint64_t sequence     = 0;
  ParameterMap  metadata;
  std::any      payload;                         // 类型擦除的业务载荷
  /* …schema 版本、stream/trace id、时间戳… */
};
using BufferPtr = std::shared_ptr<const Buffer>; // 不可变、引用计数
inline BufferPtr MakeBuffer(Buffer buffer);

// 终结事件当前只有 EOS（摘自 include/graph/model/event.h）
inline bool IsTerminalEvent(const Event& event) {
  return event.type == EventType::kEos;
}
```

### 5.3 图定义与校验

`GraphSpec` = schema 版本 + workflow id/revision + `plugins` + `nodes` +
`edges` + `completion`。`ValidateGraphSpec` 检查：schema、workflow id、节点
id 唯一、依赖节点存在、依赖无环、边引用的节点存在、完成条件合法。
`GraphLoader` 提供 JSON 双向转换（`LoadJson/LoadJsonFile/Serialize/SaveFile`）
并做最终校验。

`NodeSpec` 是运行期意图：node id、类型名、执行模式（`kSingleShot/kPerInput/ kStreaming/kReducer`）、依赖（`kStarted/kCompleted/kVerified` 条件）、参数表。

### 5.4 节点自省（NodeDescriptor / ParameterSpec）

`NodeDescriptor` 是节点类型的"工厂描述"，对标 GStreamer 的 element factory：

| 字段                                                         | 含义                                                                             |
| ------------------------------------------------------------ | -------------------------------------------------------------------------------- |
| `type_name` / `description`                              | 类型名与一句话说明                                                               |
| `supported_modes`                                          | 支持的执行模式                                                                   |
| `inputs` / `outputs`                                     | 端口模板：port id、是否必需、`Caps`（类型集合）                                |
| `parameters`                                               | `ParameterSpec` 列表：名称、`ParameterKind`、是否必需、JSON 风格默认值、说明 |
| `required_capabilities`                                    | 需要的设备/能力声明                                                              |
| `threading_model` / `max_concurrency`                    | 串行/并发，最大并发实例                                                          |
| `supported_pause_modes` / `dynamic_parameter_capability` | 暂停能力、参数可变性                                                             |

`NodeRegistry::Describe/ListTypes` 查询自省，`graph_inspect`（examples/inspect）
把它渲染为 gst-inspect 风格文本。注册表是**进程内**的：宿主注册的类型只对
宿主可见，跨进程枚举走插件（`GRAPH_PLUGIN_PATH`）。

## 6. 传输层（transport）

`Message`（类型、topic、graph/node/trace id、Status、attributes、payload）是
带外消息；框架自身使用三个 topic：`workflow/state`（工作流状态迁移）、
`node/state`（节点 prepared/running/paused/stopped 等，含状态码与 message）、
`node/error`（节点处理失败）。

`MessageBus::Subscribe(topic, options, handler)` 返回 RAII 的 `Subscription`；
`SubscriptionOptions` 携带队列容量、durable、require_ack、优先级（v1 中
durable/ack 为预留语义）。`Publish` 投递，`Drain(deadline)` 等待积压消息处理完，
`Shutdown` 关闭，`FailedHandlerCount` 报告抛异常的 handler 数。

## 7. 运行时（runtime）

### 7.1 Queue 与背压

`Queue(capacity, policy)` 是线程安全有界队列，元素是 `QueueItem`（路由三元组

+ `variant<BufferPtr, Event>`）。策略：

| 策略                              | 满时行为                               |
| --------------------------------- | -------------------------------------- |
| `kBlock`                        | 阻塞等待，直到有空间、截止时间到或取消 |
| `kDropNewest` / `kDropOldest` | 丢新 / 丢旧，`DroppedCount()` 累计   |
| `kLatest`                       | 只保留最新未读项                       |
| `kFail`                         | 返回`kResourceExhausted`             |

`Push` 返回 `PushResult{disposition: kAccepted/kDropped/kClosed, status}`；
`Read` 返回 `StatusOr<QueueItem>`，超时为 `kDeadlineExceeded`（调用方通常轮询
继续），`Close(status)` 后为 `kClosed`（终态，可携带原因）。取消 token 会唤醒
阻塞中的读写。

下文片段统一约定：`now = std::chrono::steady_clock::now()`，`5s/100ms` 为
chrono 字面量。

```cpp
Queue queue(edge.queue.capacity, edge.queue.backpressure);

// 生产方（摘自 WorkflowInstance::EmitData）：带截止时间与取消 token
QueueItem item;
item.input_port_id = route.target_port_id;
item.payload       = buffer;                      // 共享同一 BufferPtr
const auto result  = queue.Push(std::move(item), now + 5s, cancellation_);
if (result.disposition != PushDisposition::kAccepted) return result.status;

// 消费方（摘自 NodeRunner::Run）：kDeadlineExceeded → 轮询继续，kClosed → 退出
auto input = queue.Read(now + 100ms, local_cancellation_);
if (!input.ok()) {
  if (input.status().Code() == StatusCode::kDeadlineExceeded) continue;
  if (input.status().Code() == StatusCode::kClosed) break;
}
```

### 7.2 Scheduler

固定线程池（默认 `hardware_concurrency`，可指定）。`Submit(command_id, revision, task)`：

- `command_id` 在活跃期间唯一（重复提交返回 `kAlreadyExists`）；
- 返回 `OperationHandle`：`Cancel()` 触发任务 token 取消，`Wait(deadline)` 经
  `shared_future` 等待结果；
- `Shutdown()` 停止接收并回收线程。

```cpp
// 提交在活跃期按 command_id 去重；任务结束后（weak_ptr 过期）id 可复用
const auto existing = operations_.find(command_id);
if (existing != operations_.end() && !existing->second.expired())
  return handle;                                  // 以 kAlreadyExists 完成
operations_[command_id] = state;
queue_.push_back({command_id, std::move(task), state});

// 调用方视角：取消与限时等待
auto handle = scheduler_->Submit("wf/uppercase", spec.revision, task);
handle.Cancel();                                  // 触发任务内 token 取消
handle.Wait(now + 5s);                            // shared_future 等待 Status
```

工作流的节点 Run 循环、边泵、idle 监控都是 Scheduler 任务，因此 worker 数
按 `runners + edges + (idle_timeout ? 1 : 0)` 估算，保证流式节点不被饿死。

### 7.3 Node 契约与 NodeRunner

`Node` 是用户实现的处理单元。回调契约分两档（对标 GStreamer"必须实现的数据
通路 + 可选覆写"）：

| 回调                                                           | 契约               | 框架默认行为              |
| -------------------------------------------------------------- | ------------------ | ------------------------- |
| `HandleData(port, buffer, ctx, outputs)`                     | **必须实现** | 无（纯虚）                |
| `Configure(parameters)`                                      | 可选               | 返回 Ok（忽略参数）       |
| `Prepare(ctx)` / `Start(ctx)`                              | 可选               | 返回 Ok                   |
| `HandleEvent(port, event, ctx, outputs)`                     | 可选               | 返回 Ok（事件由框架传播） |
| `Pause(mode, ctx)` / `Resume(ctx)` / `Stop(reason, ctx)` | 可选               | 返回 Ok                   |

最小可用节点只需要实现数据通路——这就是"最小节点 1 个函数"的由来：

```cpp
// 摘自 examples/runtime/main.cc（省略大小写转换细节）
class UppercaseNode final : public Node {
 public:
  Status HandleData(PortId, const BufferPtr& buffer, NodeContext&,
                    OutputEmitter& outputs) override {
    const auto* input = std::any_cast<std::string>(&buffer->payload);
    Buffer output = *buffer;                     // 复制头部字段
    output.payload = prefix_ + *input;           // 替换业务载荷
    return outputs.Push(1, MakeBuffer(std::move(output)));
  }
 private:
  std::string prefix_;
};
```

`OutputEmitter` 是节点唯一的输出通道：`Push(port, buffer)` 发数据、
`SendEvent(port, event)` 发流事件、`Complete(port)` 是发送 EOS 的便捷封装。
节点不得绕过 emitter 直接触碰其他节点或队列。

`NodeRunner` 是每节点驱动器，持有：节点实例、`RuntimeContext`（workflow/node
id、取消 token、MessageBus）、容量默认 1024 的输入 `Queue`、生命周期互斥量
与暂停条件变量。职责：

- **Initialize**：`Configure` → `Prepare`，失败发布 `node/state`（configure_failed/
  prepare_failed）。
- **StartNode**：`Start`，成功后发布 running。
- **Run 循环**（在 Scheduler 任务内长驻）：

```text
loop:
  若 local/operation/workflow 任一 token 取消 → 以 kCancelled 结束
  等待非暂停（pause_changed_ 条件变量；暂停即数据静止）
  input_.Read(now+100ms)：kDeadlineExceeded → continue；kClosed → 结束
  若读到 EOS：eos_inputs_.insert(port)；all_inputs_eos = (集合大小 ≥ 已连接输入数)
  持 lifecycle_mutex_ 分发：Buffer → HandleData；Event → HandleEvent
  失败 → 发布 node/error，完成回调携带失败，结束
  若 all_inputs_eos：
      若本次运行未发出过终结事件且存在事件通道 → 构造 EOS 以 kInvalidPortId
      广播到全部输出端口（框架拥有的 EOS 传播；节点手动转发过则不重复）
      结束并回调 completion(node_id, result)
```

- **EOS 记账**：`eos_inputs_` 集合对每个输入端口幂等，全部连接输入到齐才视为
  流结束（多输入聚合语义）。

```cpp
// emitter 包装负责记账"节点自己发过终结事件"（摘自 src/node_runner.cc Run）
OutputEmitter outputs(std::move(emit_data),
  [&send_event, &terminal_event_emitted](PortId port_id, const Event& event) {
    if (IsTerminalEvent(event)) terminal_event_emitted = true;
    return send_event(port_id, event);
  });
// ...
if (all_inputs_eos) {
  // 框架拥有的 EOS 传播：节点没有手动转发过，就以 kInvalidPortId 广播全部输出
  if (!terminal_event_emitted && send_event) {
    Event end_of_stream;
    end_of_stream.type = EventType::kEos;
    result             = outputs.SendEvent(kInvalidPortId, end_of_stream);
  }
  break;
}
```

- **Pause/Resume**：`paused_` 标志 + 条件变量冻结 Run 循环；节点回调只是挂钩。
- **Stop**：`stopped_` 防重入；`RequestStop()` 取消 local token 唤醒一切等待。

### 7.4 WorkflowInstance

一次运行的全部状态。关键字段：`routes_`（`(源节点, 源端口) → 路由列表`，每条
路由含目标节点/端口、edge id、**专属 Queue**）、`input_ports_`/`output_ports_`
（`(节点, 端口名) → 数值 PortId`）、`lifecycle_order_`（拓扑序）、
`started_nodes_`/`completed_nodes_`/`closed_terminal_ports_`/`received_signals_`。

**Build（构建期）**：

1. 加载 `spec.plugins` 列出的插件。
2. 逐条边解析端口名 → 数值 PortId（同一 (节点, 端口名) 复用同一 id；边按
   顺序获得 `EdgeId = index+1`），建立 `routes_` 并为每条边创建独立 Queue
   （容量/背压取自 `EdgeSpec.queue`）。

   ```cpp
   // 每条边：解析端口 → 记录路由 → 专属队列（摘自 src/workflow_runtime.cc）
   const auto source_port =
     ResolvePort(edge.source.node_id, edge.source.port_id, true);
   const auto target_port =
     ResolvePort(edge.target.node_id, edge.target.port_id, false);
   routes_[std::make_pair(edge.source.node_id, source_port)].push_back(
     {edge.target.node_id, target_port, edge_index + 1,      // EdgeId = 序号+1
      std::make_shared<Queue>(edge.queue.capacity,
                              edge.queue.backpressure)});
   ```
3. 按依赖做拓扑序循环构造：`registry_->Create(type)` 创建节点实例（插件类型
   由 `OwnedNode` 包裹持有卸载租约），用 `Describe` 的端口模板补齐端口声明
   （未声明端口默认 `in`/`out` 一对），校验执行模式在 `supported_modes` 内、
   边引用的端口已声明、边 caps 是端口 caps 子集。
4. 创建 `NodeRunner`（传入"已连接输入数"用于 EOS 记账）并记录拓扑序。

`GraphController::Create` = 校验 + 构造实例 + 立即 `Build`，让拓扑/端口/插件
错误在 Create 时就暴露。

**Start（启动期）**：

1. 按拓扑序对全部 runner `Initialize`。
2. 若配置 `idle_timeout`，提交 idle 监控任务（10ms 轮询 `last_activity_ns_`，
   超时则完成并请求全部停止）。
3. 每条路由提交一个**边泵**任务：从边 Queue 读（100ms 轮询）→ 推入下游
   runner 输入队列（5s 截止）→ 送达终结事件后自然退出。

   ```cpp
   // 边泵任务（摘自 src/workflow_runtime.cc Start）
   for (;;) {
     auto input = route.queue->Read(now + 100ms, token);
     if (!input.ok()) {
       if (input.status().Code() == StatusCode::kDeadlineExceeded) continue;
       if (input.status().Code() == StatusCode::kClosed ||
           input.status().Code() == StatusCode::kCancelled) return Status::Ok();
       return input.status();
     }
     const bool closed = std::holds_alternative<Event>(input->payload) &&
                         IsTerminalEvent(std::get<Event>(input->payload));
     const auto pushed = runners_.at(route.target_node_id)
                           ->Push(std::move(input).value(), now + 5s);
     if (pushed.disposition != PushDisposition::kAccepted) return pushed.status;
     if (closed) return Status::Ok();               // 终结事件已送达下游
   }
   ```
4. `StartEligibleNodesLocked`：依赖满足（`kStarted` 看 `started_nodes_`，其余看
   `completed_nodes_`）的节点依次 `StartNode` 并提交其 Run 循环；进入 `kRunning`。
   节点完成后 `RunnerCompleted` 会再次触发该逻辑，形成**链式启动**。

**数据与事件通路（运行期）**：

- 外部输入：`PushBuffer/SendEvent(node, 端口名, ...)` → 校验（工作流须处于
  Running/Paused；事件须合法）→ 按名字解析数值端口 → 推入该 runner 输入队列。
- 下行数据：`HandleData` 内 `outputs.Push(port, buffer)` → `EmitData` 查
  `routes_` → 同一 `BufferPtr` 复制进各目标边 Queue（共享，不深拷贝）→ 边泵 →
  下游 `HandleData`。未知端口静默丢弃（返回 Ok）。
- 下行事件：`EmitEvent(node, port, event)`：`kInvalidPortId` 表示广播到该节点
  全部输出端口；终结事件送达后会记录 `closed_terminal_ports_` 并触发完成评估。

```cpp
// 下行数据 fan-out：同一 BufferPtr 复制进各条边（摘自 EmitData，简化）
for (const auto& route : routes_.at({source_node_id, source_port_id})) {
  QueueItem item;
  item.input_port_id = route.target_port_id;
  item.payload       = buffer;                    // 共享，不深拷贝
  const auto result  = route.queue->Push(std::move(item), now + 5s,
                                         cancellation_);
  if (result.disposition != PushDisposition::kAccepted) return result.status;
}

// 下行事件的端口匹配：kInvalidPortId 之外只投递同名端口（摘自 EmitEvent）
if (source_port_id != kInvalidPortId &&
    route_entry.first.second != source_port_id)
  continue;                                       // 非目标端口，跳过该路由组
```

- **完成条件**（`EvaluateCompletionLocked`）：

| CompletionKind              | 满足条件                                   |
| --------------------------- | ------------------------------------------ |
| `kAllRequiredEndOfStream` | `terminal_ports` 全部关闭                |
| `kAnyEndOfStream`         | 任一 terminal port 关闭                    |
| `kTaskVerified`           | `task_ids` 全部进入 `completed_nodes_` |
| `kOperatorAcknowledged`   | 收到信号`operator_acknowledged`          |
| `kExplicit`               | 收到`signal_name`                        |

  多条件按 `op` 做 AND（`kAll`）/ OR（`kAny`）。满足即迁移到 `kCompleted` 并
  `RequestStop` 全部节点。`Signal(name)` 是外部确认入口。

**Pause/Resume/Stop（控制期）**：

- `Pause(mode)`：状态须为 Running → `kPausing` → 逐 runner Pause（冻结 Run
  循环）→ `kPaused`。模式：`kQuiesce`（静止）、`kDrain`、`kFreeze`、`kSafeHold`。
- `Resume()`：`kResuming` → 逐 runner 恢复 → `kRunning`。
- `Stop(reason)`：`kStopping` → 取消工作流 token、请求全部 runner 停止、取消
  全部 operation 并逐个等待（5s）→ `scheduler_->Shutdown()` → 按**逆拓扑序**
  逐 runner `Stop` → 终态映射：`kSafety → kSafeStopped`，`kCompleted → kCompleted`，其余 → `kAborted`。析构函数兜底 `Stop(kShutdown)`。
- `Wait(deadline)`：等待进入终态（`kCompleted/kFailed/kAborted/kSafeStopped/ kRecoveryRequired`），返回 `terminal_status_`。

停止顺序是"先全面拉闸 → 等任务退出 → 再逆拓扑序回收节点"：

```cpp
// 摘自 WorkflowInstance::Stop
cancellation_.Cancel();
for (auto& runner : runners_) runner.second->RequestStop();
for (auto& operation : operations_) operation.Cancel();
for (const auto& operation : operations_)
  operation.Wait(now + 5s);                  // 全部任务退出后才关线程池
scheduler_->Shutdown();
for (auto it = lifecycle_order_.rbegin();    // 逆拓扑序
     it != lifecycle_order_.rend(); ++it)
  runners_.at(*it)->Stop(reason);
```

## 8. 插件体系（plugin）

### 8.1 NodeRegistry

类型工厂 + 自省 + 所有权。`Register(descriptor, factory)` 要求类型名非空、
`max_concurrency > 0`、类型唯一。`Create` 若命中"插件所有"的注册，会用
`OwnedNode` 包装实例——它持有插件租约（`shared_ptr<void>`），保证 `Unload`
时仍有存活实例时共享库不被真正卸载。

插件注册的 owned 作用域用**线程 id** 标记：`PluginLoader` 在调用插件注册入口
前后 `BeginOwnedRegistration/EndOwnedRegistration`，窗口内的所有注册自动归属
该插件，`Unload` 时按 owner 批量注销（`UnregisterOwned`）。

```cpp
// 创建插件节点时包一层租约（摘自 src/node_registry.cc Create）
if (owner)
  return std::unique_ptr<Node>(
    std::make_unique<OwnedNode>(std::move(owner), std::move(node)));

// 注册窗口按线程标记；窗口内该线程的一切 Register 自动携带 owner
void NodeRegistry::BeginOwnedRegistration(std::shared_ptr<void> owner) {
  std::lock_guard<std::mutex> lock(mutex_);
  registration_owners_[std::this_thread::get_id()] = std::move(owner);
}
```

### 8.2 纯 C ABI（plugin_api.h，v1）

跨编译器/跨语言的稳定边界。插件只包含这一个头、不链接 `graph_core`。

- 基础视图：`graph_string_view`、`graph_blob_view`（data+size）。
- 宿主 API `graph_host_api_v1`：alloc/free（宿主分配器）、`register_node`、
  log、now_ns；插件入口 `graph_plugin_init_v1(host, plugin_descriptor)` 校验
  `abi_version` 与 `struct_size` 后填充插件描述（name/version、`register_types`
  回调、shutdown）。所有结构只接受当前完整大小与版本，宿主 ABI 的 min/max
  均为 1；不保留旧版布局回退。
- 节点 vtable `graph_node_vtable_v1`：`create → configure → prepare → start → chain_with_events / produce / event → pause/resume → stop → destroy`。
  create、destroy 必需，chain_with_events 与 produce 至少提供一个；其余回调
  可空，宿主将空回调视为无操作。
- 数据视图：`graph_buffer_view_v1`（type_id/stream/trace、sequence、时间戳、
  metadata JSON、payload 按 `GRAPH_PAYLOAD_BYTES/UTF8/PARAMETER_JSON` 标记）、
  `graph_event_view_v1`（fields JSON）。回调后若需保留输入必须复制，输出通过
  `emit_buffer/send_event` 同步回调。
- 描述符 `graph_node_descriptor_v1`：执行模式/暂停模式位掩码、端口模板
  （caps 数组、required 策略）、线程模型、max_concurrency，以及自省元数据
  `description` 与参数表 `graph_parameter_descriptor_v1`（名称、说明、JSON
  默认值、`GRAPH_PARAMETER_*` 种类、required）。
- 宿主映射：`PluginLoader::RegisterNode` 把 ABI 描述符逐字段映射为
  `NodeDescriptor`（掩码→枚举列表、JSON 默认值→`ParameterValue`），运行时
  由 `AbiNode` 适配器把 `Node` 回调翻译成 vtable 调用（`Configure` 走
  create+configure，参数序列化为 JSON blob）。

关键结构节选（完整字段及顺序以 plugin_api.h 为准）：

```c
struct graph_node_vtable_v1 {
  graph_status_code (GRAPH_CALL* create)(void*, graph_blob_view, void**);
  graph_status_code (GRAPH_CALL* configure)(void*, void*, graph_blob_view);
  /* …prepare/start/event/pause/resume/stop/destroy… */
  graph_status_code (GRAPH_CALL* produce)(void*, void*,
      const graph_node_context_v1*, graph_emit_buffer_fn, void*,
      graph_send_event_fn, void*);
  graph_status_code (GRAPH_CALL* chain_with_events)(void*, void*,
      const graph_node_context_v1*, uint32_t input_port,
      const graph_buffer_view_v1*, graph_emit_buffer_fn, void*,
      graph_send_event_fn, void*);
};

struct graph_node_descriptor_v1 {
  uint32_t execution_modes_mask;
  const graph_port_descriptor_v1* inputs;  uint32_t input_count;
  const graph_port_descriptor_v1* outputs; uint32_t output_count;
  graph_string_view                    description;  /* 自省：一句话说明 */
  const graph_parameter_descriptor_v1* parameters;   /* 自省：参数表     */
  uint32_t                             parameter_count;
  uint32_t                             max_input_edges;
};
```

插件侧填写自省元数据的实例（摘自 examples/plugins/c_abi/plugin.cc）：

```c
#define GRAPH_STR_LIT(text) {text, sizeof(text) - 1}

const graph_parameter_descriptor_v1 kParameters[] = {
  {GRAPH_STR_LIT("prefix"),
   GRAPH_STR_LIT("Text prepended to the payload"),
   {(const uint8_t*)"\"\"", 2},          /* JSON 默认值 "" */
   GRAPH_PARAMETER_STRING, 0},
  {GRAPH_STR_LIT("uppercase"),
   GRAPH_STR_LIT("Convert the payload to uppercase when true"),
   {(const uint8_t*)"true", 4},
   GRAPH_PARAMETER_BOOLEAN, 0}};

const graph_node_descriptor_v1 kDescriptor = {
  sizeof(graph_node_descriptor_v1), 1, {0, 0},
  1u << GRAPH_EXECUTION_STREAMING, kInputs, 1, kOutputs, 1,
  GRAPH_THREADING_SERIAL, 1, 1u << GRAPH_PAUSE_QUIESCE, 0,
  GRAPH_STR_LIT("Echoes text buffers with a prefix and optional uppercasing"),
  kParameters, 2, 0};
```

### 8.3 C++ SDK

同 ABI 的便捷路径：插件包含 `plugin_sdk.h`，导出
`graph_cpp_plugin_register(NodeRegistry&)`（`GRAPH_CPP_PLUGIN_INIT` 宏），直接
注册继承 `Node` 的实现。宿主 `PluginLoader::LoadCpp(path)` 完成加载。要求宿主
与插件编译器/标准库/C++ ABI 匹配（示例宿主以 `-Wl,--export-dynamic` 导出
`graph_core` 符号供插件绑定）。需要稳定 ABI 时用 §8.2 的纯 C 路径。

```cpp
// 插件侧只需导出这一个入口（摘自 examples/plugins/cpp_sdk/plugin.cc，节选）
extern "C" GRAPH_PLUGIN_EXPORT graph::Status
graph_cpp_plugin_register(graph::NodeRegistry& registry) {
  graph::NodeDescriptor descriptor;
  descriptor.type_name   = "demo.cpp.hello";
  descriptor.description =
      "Greets text buffers with a prefix and optional uppercasing";
  descriptor.parameters.push_back(
      {"prefix", graph::ParameterKind::kString, false, std::string(""),
       "Text prepended to the payload"});
  /* …端口模板、执行模式、uppercase 参数… */
  return registry.Register(std::move(descriptor), [] {
    return std::make_unique<HelloNode>();
  });
}
```

### 8.4 graph_inspect 自省工具

gst-inspect 风格 CLI：无参数列出全部类型及一句话描述；`graph_inspect <type>`
打印 Factory Details（描述、执行模式、端口模板、参数表、暂停能力）。插件
发现顺序：`GRAPH_PLUGIN_PATH` 环境变量（冒号分隔目录/文件，对齐
`GST_PLUGIN_PATH`）→ 可执行文件同目录 `*.so` → 显式参数（前两者发现失败忽略，
显式失败报错）。每个 `.so` 先按 C ABI 尝试、再按 C++ SDK 尝试。

## 9. 并发模型

**线程清单**（全部为 Scheduler worker；worker 数 ≥ runners + edges）：

| 任务          | 数量                | 生命周期                     |
| ------------- | ------------------- | ---------------------------- |
| 节点 Run 循环 | 每个已启动节点 1 个 | Start → EOS/取消/失败       |
| 边泵          | 每条边 1 个         | Start → 终结事件送达 / 关闭 |
| idle 监控     | 0 或 1              | Start → 完成/停止           |

**锁与同步**：

| 锁                                                                 | 保护                                                  |
| ------------------------------------------------------------------ | ----------------------------------------------------- |
| `WorkflowInstance::mutex_`                                       | 状态迁移、完成/启动集合、`EvaluateCompletionLocked` |
| `NodeRunner::lifecycle_mutex_`                                   | `HandleData/HandleEvent` 分发与生命周期调用互斥     |
| `NodeRunner::pause_mutex_` + `pause_changed_`                  | 暂停标志与 Run 循环唤醒                               |
| `Queue::mutex_` + 读写条件变量                                   | 队列本身                                              |
| `NodeRegistry::mutex_`、`Scheduler::mutex_`、MessageBus 内部锁 | 各自容器                                              |

**三层取消 token**：runner 的 `local_cancellation_`（RequestStop/工作流级联）、
Scheduler 操作 token（`operation.Cancel()`）、工作流级 `cancellation_`（Stop
时统一拉闸）。Run 循环在阻塞点前后都检查三者。

**超时参数**：Run 循环与边泵读队列 100ms 轮询；跨节点/入队推送统一 5s 截止；
operation 等待 5s；外部 `PushBuffer/SendEvent` 由调用方给 Deadline。

Run 循环的取消检查与 worker 数估算：

```cpp
// 三层 token 任一取消即结束（摘自 src/node_runner.cc Run）
if (local_cancellation_.IsCancelled() ||
    operation_cancellation.IsCancelled() ||
    (workflow_cancellation_ && workflow_cancellation_->IsCancelled())) {
  result = Status::Error(StatusCode::kCancelled, "node runner cancelled");
  break;
}

// worker 数 = 节点数 + 边数 +（idle 监控 0/1）（摘自 src/workflow_runtime.cc）
scheduler_ = std::make_unique<Scheduler>(
  std::max<std::size_t>(1, runners_.size() + route_count +
                             (spec_.completion.idle_timeout.count() > 0)));
```

## 10. 工作流状态机

```text
kCreated ──Start──> kPrepared ──启动就绪节点──> kRunning
                      |                            |
                      |                     Pause  |  Resume
                      |                     v      v
                      |                  kPausing ─> kPaused ─> kResuming ─┐
                      |                                                    |
                      |<───────────────────────────────────────────────────┘
                      |（回到 kRunning）
任何非终态 ──Stop(reason)──> kStopping ──> kCompleted | kSafeStopped | kAborted
失败（Run 循环报错 / Stop 失败）──> kFailed（携带 terminal_status_）

kDraining：预留状态，当前无进入路径（见 §13）
终态集合 = { kCompleted, kFailed, kAborted, kSafeStopped, kRecoveryRequired }
```

状态迁移统一走 `TransitionTo`：原子写入 + 向 `workflow/state` 发布 Message +
唤醒 `state_changed_`（`Wait` 的等待方）。

```cpp
// 三件事缺一不可（摘自 src/workflow_runtime.cc TransitionTo，简化）
void WorkflowInstance::TransitionTo(WorkflowState state, const Status& status) {
  state_.store(state);
  if (!status.IsOk()) terminal_status_ = status;
  /* message_bus_->Publish(workflow/state 消息);
     state_changed_.notify_all();          // 唤醒 Wait() */
}
```

## 11. 错误处理与恢复语义

- 节点回调返回非 OK：`NodeRunner` 发布 `node/error`（Message 带 Status），Run
  循环结束，`RunnerCompleted` 将工作流迁移到 `kFailed` 并级联停止其余节点。
  `kCancelled` 除外——它不是失败，只是被叫停。
- `FailureClass` 指导恢复：`kRetryable` 可重试，`kUnknownOutcome` 需要对账，
  `kSafetyCritical` 触发安全停止路径（`StopReason::kSafety → kSafeStopped`）。
- 边队列关闭（`kClosed`）与 EOS 是两种终结：前者是基础设施级，后者是流语义级。
- 外部输入在工作流非运行态时被拒绝（`kFailedPrecondition`），避免静默丢数据。

## 12. 设计权衡（与 GStreamer 对照）

| 议题           | GStreamer                                 | graph                                   | 取舍                                  |
| -------------- | ----------------------------------------- | --------------------------------------- | ------------------------------------- |
| 必须实现的回调 | 仅数据通路（`create/render/transform`） | 仅`HandleData`                        | 其余全部默认化，最小可用节点 1 个函数 |
| EOS 传播       | pad 层自动传播                            | 框架在全部输入 EOS 后广播（节点可接管） | 直通节点零事件代码                    |
| 事件/查询拦截  | vfunc + chain up                          | `HandleEvent` 覆写                    | 简化：无 query 体系                   |
| 状态机         | GObject 状态变更 vfunc                    | 框架独占，节点不参与                    | 少一层样板，牺牲自定义状态权          |
| 自省           | factory + pspec + gst-inspect             | `NodeDescriptor` + `graph_inspect`  | 参数表驱动，JSON 默认值               |
| 语言边界       | GObject/C                                 | 纯 C ABI v1 + C++ SDK                   | 双路径：稳定 ABI vs 表达力            |

其他关键取舍：

- **每边独立有界队列 + 独立边泵**：背压天然作用于逐跳，fan-out 共享 Buffer
  不复制；代价是线程数与边数线性相关。

  ```cpp
  routes_[std::make_pair(edge.source.node_id, source_port)].push_back(
    {edge.target.node_id, target_port, edge_index + 1,
     std::make_shared<Queue>(edge.queue.capacity, edge.queue.backpressure)});
  ```
- **流式 Run 循环占一个 worker**：节点处理天然串行（配合
  `threading_model/max_concurrency` 声明），避免节点内部加锁；CPU 密集图需要
  调大 worker 数。

  ```cpp
  operations_.push_back(scheduler_->Submit(
    spec_.workflow_id + "/" + node_id, spec_.revision,
    [weak_workflow, runner, node_id](const CancellationToken& token) {
      return runner->Run(token, /*emit_data*/ …, /*send_event*/ …,
                         /*completion*/ …);   // 长驻一个 worker 直到 EOS/取消
    }));
  ```
- **注册表进程内**：不引入全局守护/IPC；跨进程复用走插件 + `GRAPH_PLUGIN_PATH`。

## 13. 已知限制与扩展方向

- `IsTerminalEvent` 仅识别 EOS；flush/seek 等事件的自动传播尚未定义。
- `SubscriptionOptions` 的 durable/require_ack 为预留字段，未实现持久化。
- `WorkflowState::kDraining` 与暂停模式 `kDrain` 均为预留：状态机未进入
  kDraining，暂停语义对全部模式一致（冻结 Run 循环）。
- 无动态改图（`revision` 字段已预留）；改图需销毁重建实例。
- `kReducer`/`kPerInput` 等执行模式由节点语义自证，调度器尚未差异化调度。
- 恢复策略（`kRecoveryRequired` 状态后的对账/重放）需在生产集成中扩展。
