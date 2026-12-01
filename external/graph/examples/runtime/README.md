# Runtime 示例

本目录只演示框架运行时：节点注册、GraphSpec 构建、WorkflowRuntime、NodeRunner、
Queue、Scheduler 和 MessageBus。示例中的数据由宿主通过 `PushBuffer()` 注入，节点
输出由 Edge/Queue 自动路由到下游节点。

运行：

```bash
./build/examples/graph_runtime_example
```
