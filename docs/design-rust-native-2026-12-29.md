# C++ 宿主中的 Rust 原生模块

[English](design-rust-native-2026-12-29.en.md)

实验性实现 · [#1525](https://github.com/arcships/rutis/issues/1525)

## 问题与决定

需要在保留预编译交付的同时复用 C++ 的事务换代。作者显式选择 rust-native，交付单个目标平台的 cdylib。原 rust 继续使用独立进程，包更新禁止改变种类。只装载可信代码。非法访存或 abort 会终止整个宿主。

## 开发者看到什么

- 作者执行 `rutis new textkit --kind rust-native`，看到 `created textkit (rust-native)`。Windows x64 上执行 `rutis build` 看到 `built textkit (windows/x86_64)`。没有 Cargo 时输出 `rutis: Rust build requires Cargo on PATH or CARGO`。
- 组装者执行 `rutis add textkit@^1.0.0`，无其他依赖时两行输出为 `textkit@1.0.0 rust-native (direct)` 和 `1 package(s)`。执行 `rutis invoke textkit.calls` 输出 `0`。未安装时宿主报 `rutis-host: missing native Rust plugin: textkit, run build or install`。
- 宿主开发者使用 `rust-native:textkit`，inspect 中 backend 为 `rust-native`。迁移只读旧快照，候选启动失败时旧绑定继续服务。忙碌时核心报 `textkit: state busy, retry reload`。
- 部署者使用 `rutis bundle`，解压后执行 `run.ps1 invoke textkit.read '[]'` 输出 `1`。Rust 工具链仅用于作者显式构建。

## 与总方案的差异

走版本化 C 入口和借用的 Module API 1 帧，不经过协议会话。宿主提供同步方法、服务注入、事件、隔离、取消与清理。声明显式列出方法和配置结构。每次调用借用独立的帧，值和状态以 JSON 传递，禁止保留指针、后台线程或卸载后仍可触发的回调。模块不能共享 Rust 布局和分配器所有权。版本迁移在候选启动时完成，拒绝不支持的版本。Core 在每个实例内串行执行并拒绝循环调用。监听器在写入期间延迟换代，自动重试。外部副作用不可回滚。状态仅在同一宿主内存中保留。远程仍通过宿主节点提供服务。

## 验收

用 [rust_native_workflow.py](../cpp/tests/rust_native_workflow.py) 和真实 crate 检查进程身份、跨语言调用、写入期间换代、结构变更、失败回滚和无 Rust 环境下的打包部署。Windows 开发机运行 `python -B cpp/package_ftlc.py --native-demo-out target/rutis-native-demo` 可导出示例。
