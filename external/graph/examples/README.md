# 示例索引

每个子目录只演示一类公共能力；所有顶层构建产物统一输出到 `build/examples/`。

| 目录 | 主要内容 | 运行命令 |
| --- | --- | --- |
| `model/` | GraphLoader、JSON 反序列化、校验、序列化和保存 | `graph_model_example` |
| `runtime/` | Node 注册、Graph 运行、Buffer/Event、Edge、生命周期和 MessageBus | `graph_runtime_example` |
| `streaming/` | source→decode→infer→osd 流式流水线：JSON 配置加载、图内自驱产数、背压、EOS 自动传播和完成条件 | `graph_streaming_example` |
| `queue/` | 有界 Queue、背压、Buffer/Event 顺序和 Event 保护 | `graph_queue_example` |
| `scheduler/` | Scheduler、OperationHandle、等待和取消 | `graph_scheduler_example` |
| `message_bus/` | MessageBus 发布、订阅和 Drain | `graph_message_bus_example` |
| `plugins/c_abi/` | 稳定 C ABI v1 插件、完整生命周期和动态加载 | `graph_c_abi_example` |
| `plugins/cpp_sdk/` | C++ Node 插件注册和动态加载 | `graph_cpp_sdk_example` |

构建：

```bash
cmake -S . -B build
cmake --build build -j
```

运行全部示例：

```bash
./build/examples/graph_model_example \
  examples/model/pipeline.json /tmp/pipeline.out.json
./build/examples/graph_queue_example
./build/examples/graph_scheduler_example
./build/examples/graph_message_bus_example
./build/examples/graph_runtime_example
./build/examples/graph_streaming_example
./build/examples/graph_c_abi_example
./build/examples/graph_cpp_sdk_example
```

两个插件宿主默认加载 `build/examples/` 中与自己同目录的 `.so`，也可以把其他
插件路径作为第一个参数传入。
