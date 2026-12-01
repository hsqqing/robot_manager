# 测试布局

测试按框架职责分目录，每个可执行文件只验证一个边界：

```text
tests/
├── common/       Status、StatusOr
├── model/        Parameter、Buffer、Event、GraphLoader
├── runtime/      Queue、Scheduler
├── transport/    MessageBus
├── plugin/       NodeRegistry、PluginLoader
├── integration/  WorkflowRuntime 的端到端闭环
└── support/      无第三方依赖的统一断言和测试入口
```

构建并运行全部测试：

```bash
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure
```

测试不依赖 GoogleTest 等外部框架。`tests/support/test.h` 提供带文件、行号和
错误详情的断言宏，适合在最小环境中验证 ABI、运行时并发和插件加载行为。
