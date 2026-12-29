# C++ 宿主的 Rust 进程插件

[English](design-rust-plugin-runtime-2026-12-29.en.md)

实验性实现 · [#1525](https://github.com/arcships/rutis/issues/1525)

## 问题和决定

之前 rust: 只能由独立验证程序注册。正式入口将一个插件及其 Cargo 依赖编译成一个目标平台可执行文件。普通用户安装二进制，避免把 Cargo 加到宿主、安装器或源码监听器的执行路径。选择进程隔离以免要求 Rust 动态库 ABI 一致。插件信任级别与本机程序相同。

## 开发者看到什么

- 插件作者运行 `rutis new textkit --kind rust` 得到 `created textkit (rust)`。在项目里运行 `rutis build` 后 `rutis publish` 输出 `published textkit@1.0.0`。没有工具链时提示 `rutis: Rust build requires Cargo on PATH or CARGO`。源码已编辑时重新 build。
- 组装者运行 `rutis add textkit@^1.0.0` 得到 `textkit@1.0.0 rust (direct)` 和 `1 package(s)`。缺少兼容包时提示 `rutis: no compatible package: textkit (^1.0.0)`，请作者发布目标平台的包。运行 `rutis invoke textkit.read` 输出 `1`。
- 宿主嵌入者在行中写 `{"id":"text","name":"rust:textkit"}`。宿主按模块定位程序，也可提供 runtimes.rust.binaries。不存在时提示 `rutis-host: missing Rust plugin: textkit, run build or install`。
- 部署者使用 `rutis bundle` 后解压运行，交付物含程序及依赖清单，不需要 Rust 工具链。请只从可信仓库安装。

## 规则、兼容性与总体方案差异

沿用协议 5 和 pluginApi 3，通过本地回环通道连接。每个实例有独立 Rust 状态，方法显式声明，注入和生命周期由 Core 驱动。每次请求独立执行，不声明单栈。仅支持 JSON 数据及本机通道，不提供原 Rust 动态库兼容层或直接远程 WebSocket 端点。跨设备仍由 C++ 节点托管。Windows 从私有副本运行以允许替换文件。二进制换代重新初始化 Rust 状态。其它模块未改变 Rust 依赖时复用进程。发布包按平台和版本区分，锁中包含内容摘要。Cargo 仅由 build 显式调用，依赖更改后由作者更新 Cargo.lock。

## 实施与验收

Rust SDK、C++ 适配器和包工具分别验收。使用真实 crate、C++ 和 Python 对同一项目测试双向调用、状态隔离、失败回滚、热更新和离线部署。

在 Windows x64 运行 [rust_workflow.py](../cpp/tests/rust_workflow.py)。仅作者侧需要工具链。消费端排除 cargo、rustc、rustup，隔离缓存并记录工具启动。测试覆盖 unicode-segmentation、semver、serde_json、错误类型、panic、并发在途调用、两个租户、无效候选和修复后的换代。通过 `python -B cpp/package_ftlc.py --rust-demo-out target/rutis-rust-demo` 复现安装版开发工具的验收。详见[使用指南](../cpp/rust.md)。
