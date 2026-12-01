# C ABI 插件示例

本目录是完整的稳定 ABI 示例：

- `plugin.cc` 实现插件初始化、类型注册、配置解析和 Node 全生命周期；
- `chain` 处理 Buffer，`event` 转发 Event；
- `host.cc` 从 `.so` 注册节点，建立 `echo -> sink` Graph 并完整运行；
- `CMakeLists.txt` 用于只依赖公共 ABI 头文件、独立构建插件。

顶层构建后直接运行：

```bash
./build/examples/graph_c_abi_example
```

独立构建 `.so`：

```bash
cmake -S examples/plugins/c_abi -B /tmp/graph-c-abi \
  -DGRAPH_INCLUDE_DIR=$PWD/include
cmake --build /tmp/graph-c-abi
./build/examples/graph_c_abi_example \
  /tmp/graph-c-abi/libgraph_c_abi_plugin.so
```
