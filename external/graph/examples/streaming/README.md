# 流式视频分析流水线示例（source → decode → infer → osd）

演示一条图内自驱动、由 JSON 配置驱动的持续流水线，对应真实业务里的
"码流源 → 解码 → 推理 → 叠加渲染"：

```text
[main: 1个触发包] --> source --video/raw--> decode --video/frame--> infer --video/frame--> osd
                    (图内持续产数) 解码帧        (模拟NPU,       画框并打印
                                                附检测框)       (terminal: osd.out)
```

source 节点收到一个触发 Buffer 后，在自己的 `HandleData` 里循环生成 1000 个
码流包并持续 `Push` 给下游；发完后通过 `outputs.Complete()` 自行发送 EOS，
框架把 EOS 沿 source→decode→infer→osd 自动传播，`osd.out` 关闭后触发
完成条件，`Wait()` 返回。main 只负责注册节点、从 JSON 加载图、发触发包和
等待，不参与数据面。

## 运行

```bash
cmake -S . -B build && cmake --build build -j
./build/examples/graph_streaming_example                       # 默认加载 examples/streaming/pipeline.json
./build/examples/graph_streaming_example my_pipeline.json      # 显式指定配置
```

预期输出（各节点线程并发，打印会交错；`report_every=100` 抽样，约 2 秒）：

```text
[bus] workflow state: prepared
[bus] workflow state: running
source: generated packet #100 (4096 bytes)
...
source: generated packet #1000 (4096 bytes)
decode: packet #100 -> 64x36 RGB frame (6912 bytes)
infer: frame #100 -> 1 box(es): person=0.60
osd: frame #100 drew 1 box(es) [person 0.60 @(20,16) 12x9] color=green
...
infer: frame #400 -> 0 box(es)
osd: frame #400 drew 0 box(es) color=green
...
osd: frame #1000 drew 2 box(es) [person 0.85 @(8,16) 12x9] [vehicle 0.85 @(17,7) 12x9] color=green
osd: end of stream, rendered 1000 frames, 1364 boxes total
[bus] workflow state: completed
workflow completed
```

第 400 帧画了 0 个框：两个候选框分数都低于 `confidence_threshold=0.6`，
展示了参数过滤。把任意节点的 `report_every` 设为 1 即可逐条打印全部数据。

## JSON 驱动图生成

图拓扑完整描述在 [pipeline.json](pipeline.json) 里，main 中只需：

```cpp
auto loaded = GraphLoader().LoadJsonFile(pipeline_path);   // 读取 + ValidateGraphSpec
auto workflow = GraphController(registry, bus).Create(std::move(loaded).value());
```

JSON 字段与 GraphSpec 的对应关系（解析实现见 `src/graph_loader.cc`）：

| JSON                                       | GraphSpec                   | 说明                                                                                           |
| ------------------------------------------ | --------------------------- | ---------------------------------------------------------------------------------------------- |
| `schema_version` / `workflow_id`       | 同名                        | 必填                                                                                           |
| `nodes[].id` / `type`                  | `node_id` / `type_name` | `type` 必须已在 registry 注册                                                                |
| `nodes[].execution_mode`                 | 同名                        | `single_shot`/`per_input`/`streaming`/`reducer`                                        |
| `nodes[].parameters`                     | `parameters`              | 数值→int64/double，字符串→string；未知参数会校验失败                                         |
| `nodes[].depends_on`                     | `dependencies`            | 流式节点不要用，见下文说明                                                                     |
| `edges[].from` / `to`                  | `source` / `target`     | `{node, port}`；端口名按 descriptor 校验                                                     |
| `edges[].caps`                           | `caps.types`              | 必须同时被两端端口的 caps 覆盖                                                                 |
| `edges[].queue`                          | `queue`                   | `capacity` + `backpressure`: `block`/`drop_newest`/`drop_oldest`/`latest`/`fail` |
| `completion.conditions[].kind`           | 同名                        | `all_required_eos`/`any_eos`/`task_verified`/`operator_acknowledged`/`explicit`      |
| `completion.conditions[].terminal_ports` | 同名                        | 格式为`节点ID.输出端口名`，必须是已声明的输出端口                                            |

校验失败（文件不存在、JSON 不合法、端口/参数对不上）时 `LoadJsonFile` 返回
错误 Status，示例会打印并退出。`GraphLoader` 还提供 `LoadJson`（从字符串
加载）、`Serialize`/`SaveFile`（序列化回 JSON，可用于生成配置模板）。

## 示例覆盖的框架能力

| 能力                 | 体现在                                                                                                                      |
| -------------------- | --------------------------------------------------------------------------------------------------------------------------- |
| JSON 配置驱动        | `GraphLoader::LoadJsonFile` 加载 `pipeline.json` 并严格校验                                                             |
| 图内自驱动数据源     | `SourceNode` 用"触发 + 突发"模式：`HandleData` 是节点唯一能拿到 `OutputEmitter` 的回调，在其中循环产数并持续 `Push` |
| 节点自行结束流       | `outputs.Complete(port)` 发送 EOS；节点自行发过终结事件后框架不会重复广播                                                 |
| EOS 自动传播         | 全链只有 source 发一次 EOS，decode/infer 不写任何事件转发代码                                                               |
| 各级数据打印         | source/decode/infer/osd 都按`report_every` 抽样打印自己看到的数据                                                         |
| 有界队列与背压       | `source→decode`、`decode→infer` 容量 4 + `kBlock`；infer 最慢，队列填满后阻塞逐级传导回 source 的 `HandleData`    |
| 参数注入与校验       | 各节点`Configure` 里 `ReadInt/ReadDouble/ReadString` 读取并校验类型                                                     |
| gst-inspect 风格自省 | `NodeDescriptor` 声明端口 caps、参数表，可用 `graph_inspect` 查看                                                       |
| 完成条件             | `kAllRequiredEndOfStream` 监视 terminal 端口 `osd.out`（已声明、未连接，EOS 广播仍会关闭它）                            |
| 带外观测             | `MessageBus` 订阅 `workflow/state` 与 `node/error`                                                                    |

## 关键代码导读

- `SourceNode`：循环 `frame_count` 次生成码流包（sequence、timestamp、
  `stream_id` 由源节点打上），`Push` 在下游队列满时阻塞——背压直接作用在
  源节点上。循环结束后 `Complete(kPortOut)` 结束流。
- `DecodeNode`：解出帧后把宽高、像素格式放进 `Buffer::metadata`，像素放进
  `Buffer::payload`（`std::any` 可直接承载业务结构体），透传
  `sequence`/`timestamp_ns`。
- `InferNode`：模拟推理耗时后生成确定性检测框，写入
  `metadata["detections"]`（`ParameterArray`，每项是一个 `ParameterObject`）。
  注意 `Buffer` 是 `shared_ptr<const Buffer>`，附加结果必须复制一份再下发；
  真实实现应通过 payload 内的 `shared_ptr` 共享像素，避免整帧拷贝。
- `OsdNode`：读取检测框并"画框"（按 `report_every` 抽样打印），用
  `sequence` 检测丢帧空洞，EOS 时打印总数。
- `main`：注册类型 → `GraphLoader::LoadJsonFile` → `GraphController::Create`
  → `Start` → 推一个触发 Buffer → `Wait` → `Stop` + `bus.Drain`。

## 重要：流式节点不要用 depends_on 串成链

当前运行时只在 `Start()`、`Resume()` 或依赖节点 Run 循环退出（`RunnerCompleted`）
时重新评估启动条件。如果写成 `decode 依赖 source(started)`，decode 要等
source 的 Run 退出才会启动，而流式 source 几乎不退出——队列填满后整条
流水线停摆。小数据量（如 tests/integration 里的单条数据）不会暴露这个问题。

正确做法：流式节点不写 `depends_on`，四个节点在 `Start()` 时一起启动，
靠 Edge 队列与背压自然协调节奏。`depends_on` 适合单发任务图（单帧处理、
批任务编排）。

## 扩展点

- **丢帧策略**：把 JSON 里 Edge 的 `backpressure` 换成 `drop_oldest`/`latest`，
  osd 的空洞检测就会开始打印丢帧，适合"实时性优先"的场景。
- **暂停/恢复**：`workflow->Pause(PauseMode::kQuiesce)` /
  `Resume()` 可在运行中动态调节。
- **插件化**：四个节点目前注册在宿主进程内；按
  `examples/plugins/cpp_sdk/` 的方式移入 `.so` 后，
  通过 JSON 的 `plugins` 字段或 `PluginLoader` 加载即可，GraphSpec 无需改动。
- **真实数据源**：把 `SourceNode` 里的循环换成文件/RTSP 读取循环即可，
  框架侧模式完全一致。
