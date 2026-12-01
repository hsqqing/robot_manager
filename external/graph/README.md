# graph

`graph` 是一个 C++17 工作流图运行时核心，提供图定义校验、节点/事件契约、有界数据管道、节点注册、插件加载和 JSON pipeline 序列化能力。

JSON 示例使用只读的 header-only [nlohmann/json](https://github.com/nlohmann/json)，
系统需要能够找到 `nlohmann/json.hpp`（例如 Debian/Ubuntu 的
`nlohmann-json3-dev` 包）。

快速了解和运行示例：

1. 阅读 [框架与代码指南](docs/framework-guide.md)。
2. 构建：`cmake -S . -B build && cmake --build build -j`。
3. 运行 Runtime 示例：`./build/examples/graph_runtime_example`。
   流式流水线示例（source→decode→infer→osd）：`./build/examples/graph_streaming_example`。
   JSON 模型示例：`./build/examples/graph_model_example examples/model/pipeline.json /tmp/pipeline.out.json`。
4. 测试：`ctest --test-dir build --output-on-failure`。

详细 API 和运行说明见 [框架与代码指南](docs/framework-guide.md)；分层架构、
模块内部设计、并发模型与状态机见 [框架详细设计](docs/framework-design.md)。

框架公共 API 包括 `NodeRegistry`（节点工厂注册/创建）、`PluginLoader`（加载
`graph_plugin_init_v1` `.so`）以及 `GraphLoader::LoadJsonFile` /
`GraphLoader::LoadJson` / `GraphLoader::Serialize`（pipeline JSON 双向转换）。

纯 C 嵌入接口位于 `include/graph/embed/embed_api.h`。默认构建的
`graph_embed` 目标生成 `libgraph.so`；`graph_test_embed` 使用
`graph_demo_nodes` 插件验证输入、输出及工作流生命周期，并纳入 CTest。

示例按能力分组：`examples/runtime` 演示运行时闭环，`examples/model` 演示
GraphSpec/JSON，`examples/plugins` 集中演示 C ABI 和 C++ SDK 插件。
