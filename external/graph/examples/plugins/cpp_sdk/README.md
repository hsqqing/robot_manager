# C++ SDK 插件示例

本目录展示直接继承 `Node` 的 C++ 插件。它可以使用完整 C++ API，但宿主与插件
必须使用兼容的编译器、标准库和编译选项。

- `plugin.cc` 实现并注册 Node；
- `host.cc` 动态加载插件，通过 WorkflowRuntime 驱动生命周期；
- `CMakeLists.txt` 支持单独编译插件。

顶层构建后直接运行：

```bash
./build/examples/graph_cpp_sdk_example
```
