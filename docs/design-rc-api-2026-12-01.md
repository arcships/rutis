# 首个 RC 前的公开 API 设计

[English](design-rc-api-2026-12-01.en.md)

状态：定稿，2026-12-01。本次复核补充了超时取消、可运行的 launcher 与 TypeScript 示例，以及混合依赖的等待行为。基线为 v0.25.1。关联 [#1475](https://github.com/arcships/rutis/issues/1475) 和 #1485–#1490。

## 现状

Swift 两个各耗时 620 ms 的清理，在 0.9 秒的停机预算下耗时 1.28–1.31 秒。指南已经把预算描述为所有插件共用。Rust 宿主迁移指南推荐了五个未列入兼容承诺的 launcher。Kotlin 的 JVM ABI 同时列有实现类与 KSP 写入下游的接口。Rust 等待、TypeScript 生成类型、移动端监听均有现成调用方，需要把用法写准。

## 决策与规则

1. Swift 从开始清理会话起用单调时钟计一次时，按装载逆序清理。到期时卸下剩余行，移除它们的注册，提交监听任务和 `ctx.spawn` 任务的取消请求，丢弃尚未开始的 effect，再关闭连接。正在执行的 effect 可以稍后完成。Kotlin 已共用这段预算。逐行重新计时会把停机时间成倍拉长。
2. 承诺现有 `connect::SpawnPlugin` 与 `languages::{node,python,go,swift,bun}::launcher`（每种语言一个函数）的路径和调用签名。运行时发现和 CLI 配置留给宿主实现。另建工厂会让旧宿主迁移。
3. 支持已记录的 Kotlin 作者 API，以及 KSP 生成代码、独立测试 SDK 实际依赖的接口。完整保留 JVM 和 Android 的 ABI 清单。`internal.Counter`、`internal.Queue` 等实现类维持目前可见性；此时隐藏会影响外部源码。
4. Rust 保留现有等待方法和错误分类。等已提交的工作用句柄本身，确认插件已启动用 `running(limit)`，等待未来出现的提供者用 `watch()`。Dim 在测试里断言启动，在会话结束时订阅状态。这两条路径均能用现有接口表达。
5. TypeScript 的 marked-services 示例用生成的 `Services` 键约束当前上下文取服务的方法。保留必需/可选依赖声明和动态调用。调用方仅靠类型声明即可实现。
6. 端口写 0 时继续从既有监听日志取得实际地址。Swift 和 Kotlin 测试已消费这行，已核对的 RCP 下游提供自己的 link。出现需要在连接前将地址交给其他组件的实际 App 时，再评估同进程取值入口。

## 开发者看到什么（What developers see）

- **App 持有者。** 预算 1 秒，先后清理 beta、alpha 各需 0.6 秒时，Swift 可为第二行输出下列诊断并关闭连接。`stop()` 返回时，这些行已无法注册新的工作。取消回调、对象析构和已开始的 effect 都可以稍后完成。监听绑定到 41000 端口时，Swift 日志回调收到 `rutis: listening on ws://127.0.0.1:41000/rutis`，Kotlin 回调收到 `listening on ws://127.0.0.1:41000/rutis`。将其中的 URL 交给对端。

  ```text
  rutis: gave up the cleanups of row alpha and those after it: they did not finish within 1s
  ```

- **Rust 嵌入宿主。** 现有 `rutis_host::languages::go::launcher` 等导入继续编译。只有一个必需服务且尚无提供者时，`(&view).await` 可以返回 `Ok(())`，状态为 `Pending`；`view.running(limit)` 立即返回行诊断。服务类型为 `rutis_api_review_probe::Missing` 的例子输出 `Consumer: waiting for rutis_api_review_probe::Missing (service missing)`。注册服务后同一句柄可以进入 `Active`。处于 `Pending` 的行在所有未满足的依赖均为 `Missing` 时立即返回诊断。如果另一个提供者仍在装载，等待可以持续到期限。
- **插件作者。** 在带类型的示例中，`services.use('calendar')` 返回 Calendar。拼错调用时 TypeScript 6.0.3 在该处报告 `TS2345: Argument of type '"calender"' is not assignable to parameter of type '"calendar"'.`。改正服务名即可。直接使用未检查的可选结果仍会收到 TypeScript 的 possibly undefined 诊断。Kotlin 源码、生成的适配器和旧客户端继续使用原声明。
- **部署者。** CLI 输出和会话协议兼容。调用方只需要理解已有的预算和服务名。

## 兼容、迁移与验收

多个清理合计耗时过长的 App 可以缩短清理或增大共用预算。其他五项保留既有写法和二进制入口。对端协商沿用现有协议。#1485 从 App 停机覆盖成功与超时，#1486 编译五种调用，并从项目的包安装目录启动 Node 和 Bun，#1487 核对旧 Kotlin/Java/KSP 调用方和 Android/JVM ABI，#1488 验证提供者迟到及依赖同时缺失和装载中的情形，#1489 编译正确键、错拼、可选和动态调用，#1490 用既有监听测试守住日志。
