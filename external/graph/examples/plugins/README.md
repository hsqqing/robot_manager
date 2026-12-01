# Plugin 示例

两个子目录展示同一节点如何通过不同 ABI 提供：

- `c_abi/`：只依赖稳定的 C ABI v1，可独立编译和加载；
- `cpp_sdk/`：直接使用 C++ Node 接口，功能完整但要求匹配编译器 ABI。

两个宿主都通过 `WorkflowRuntime` 执行节点，不再手写生命周期调度。顶层构建会
同时生成 host 和插件，统一放在 `build/examples/`；host 无参数运行时会自动加载
同目录插件。

每个插件目录都提供独立的 `CMakeLists.txt`。C ABI 插件只包含公共 ABI 头文件，
可以跨编译器构建；C++ SDK 插件只编译节点代码，由宿主导出 `graph_core` 符号，
避免在插件中链接第二份运行时实现。
