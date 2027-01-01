# 在 Rutis C++ 宿主中使用 Rust 插件

[English](rust.en.md)

Rutis 用 `rust:名称` 加载预编译的本机程序。C++ 宿主、常规安装、测试、热重载与打包都不需要 Cargo。只安装来自可信作者的插件，程序会以当前用户权限运行。开发命令需要 Python 3.12+。下列 PowerShell 示例在 Windows SDK 的解压目录运行。仓库中的入口是 `cpp/rutis.ps1`，Unix 安装目录使用 `./rutis`。

## 进程内插件和状态迁移

macOS 上，作者的 Cargo 构建使用动态 Rust 标准库，需有匹配的 `libstd-*.dylib` 和 Xcode 命令行工具。包把该库和摘要一起交付，消费端无需 rustup。升级时标准库可以留在进程中，插件镜像必须可释放。[dyld 的加载规则](https://github.com/apple-oss-distributions/dyld/blob/main/common/MachOAnalyzer.cpp#L2677-L2690)会保留带线程局部存储描述符的镜像。旧版单文件包需重新构建。如果插件自身或依赖仍带有这些描述符，构建会提示 `native Rust plugin contains thread-local storage, use rust: instead`。这类插件使用 `rust:`。

用 `rust-native:名称` 运行可信的 Rust 动态库。它与 C++ 插件共享宿主进程、服务图和事务式热更新。需要崩溃隔离时继续使用 `rust:名称`。已安装的包不能通过 update 更改运行模式。

在 Windows SDK 旁将 native-demo-sources.zip 解压到 demo 目录。只使用预编译产物时执行以下命令。此示例需要 Python 3.12+。

```powershell
$r = (Resolve-Path .\rutis.ps1).Path
$env:RUTIS_REGISTRY = (Resolve-Path ..\demo\registry).Path
& $r -C ..\demo\shop install --frozen
& $r -C ..\demo\shop test
& $r -C ..\demo\shop dev --stdio
```

在同一个会话里逐行输入。先查看进程号，调用一次 welcome，再查看快照，重载后可检查计数是否延续。

```json
{"op":"call","target":"textkit.pid"}
{"op":"call","target":"welcome.read"}
{"op":"call","target":"textkit.snapshot"}
{"op":"reload","refresh":["textkit"]}
{"op":"call","target":"textkit.snapshot"}
{"op":"inspect"}
{"op":"shutdown"}
```

welcome.read 返回 `18`，两次快照的 stats.total 均为 1。inspect 中 modules.textkit.backend 为 rust-native，graph.textkit.state_version 为 2。离线应用解压后直接运行 `.\run.ps1 invoke welcome.read '[]'`。

作者可用 `new words --kind rust-native` 创建独立包，或在应用里用 `plugin words --lang rust-native`。在 words/src/lib.rs 实现 NativePlugin，通过 `export_native!(TextKit)` 导出入口。运行 `build words` 或在独立包内运行 `build`，首次构建后可加 --locked。Cargo 输出 cdylib，按平台发布 DLL、SO 或 dylib。作者侧会在独立进程中读取动态库清单。发布和安装使用下文的通用命令。修改本地 Rust 源码后显式 build，开发宿主监听生成的库。安装包通过 update 换代。其它插件的编辑不会调用 Cargo。

Rust 类型、内存分配器和指针都留在本代库内。通过 `ctx.state()?` 读取当前实例的 JSON 快照，`ctx.save(value)?` 暂存写入。调用成功才提交。相同版本沿用旧快照。字段变更时提升 STATE_VERSION 并在 NativePlugin 实现中迁移，例如将 calls 改为 stats.total。

```rust
const STATE_VERSION: u32 = 2;

fn migrate(previous: u32, state: Value) -> Result<Value> {
    match previous {
        0 => Ok(json!({"stats": {"total": 0}})),
        1 => {
            let n = state["calls"].as_u64().ok_or("bad v1 count")?;
            Ok(json!({"stats": {"total": n}}))
        }
        2 => Ok(state),
        _ => Err("unsupported state version".into()),
    }
}
```

宿主串行处理单个实例的调用。文件监听器遇到在途写入会延迟重试。升级已安装的依赖时，候选迁移或 start 失败会保留旧版服务、包树和锁文件。见[升级恢复](packages.md#升级失败与恢复)。外部副作用不会回滚。快照不跨宿主重启。可以使用 start、call、event、stop、ctx.call、ctx.emit、ctx.cancelled 等接口。禁止在调用后保留上下文、回调、带析构器的线程局部变量或仍在运行的线程。普通 unwind 型 panic 转成调用错误，abort 和非法内存访问可能终止宿主。依赖外部动态库的 crate 需要在目标环境单独满足依赖。

## 进程插件示例

将 rust-demo-sources.zip 解压到 SDK 旁的 demo 目录。设置路径后，以下操作不需要 Rust。

```powershell
$r = (Resolve-Path .\rutis.ps1).Path
$env:RUTIS_REGISTRY = (Resolve-Path ..\demo\registry).Path
& $r -C ..\demo\shop install --frozen
& $r -C ..\demo\shop verify
& $r -C ..\demo\shop test
& $r -C ..\demo\shop invoke welcome.read
& $r -C ..\demo\shop dev --stdio
```

单次调用输出 `18`。开发会话中逐行发送请求。

```json
{"op":"call","target":"textkit.pid"}
{"op":"call","target":"welcome.read"}
{"op":"call","target":"textkit.calls"}
```

welcome.py 调用 C++ 的 metrics，后者调用 Rust textkit。输入有三个用户可见字符。演示的 1.2.0 版特意把统计值加 1，C++ 再乘 2，Python 加 10，结果为 18。修改 welcome.py 或 metrics/plugin.cpp，保存后等 reloaded，再发请求即可核对 PID 和计数。退出用 `{"op":"shutdown"}`。textkit.read 还会调用 C++ 的 counter。textkit.compatible 使用 semver。textkit 向 C++ audit 发送事件。

## 进程插件的作者构建与发布

只有制作 Rust 产物的机器需要 Cargo、rustc 和本地链接器。SDK 使用 Rust 2021，最低 Rust 1.88，项目自带独立 Cargo 工作区，不加入原 Rust 宿主的依赖树。使用新的目录仓库避免与示例版本重名。

```powershell
$r = (Resolve-Path .\rutis.ps1).Path
$env:RUTIS_REGISTRY = Join-Path $PWD "my-registry"
& $r new words --kind rust
& $r -C words build
& $r -C words test
& $r -C words publish
```

项目根为 words，模块在 words/words/。在 src/main.rs 实现插件，在 Cargo.toml 增加 crates。默认模板使用 unicode-segmentation。提交源码、sdk、Cargo.toml、Cargo.lock、rutis.package.json、rutis.lock 和 rutis.json。CI 用 `build --locked`。应用内也可以用 `plugin words --lang rust` 加入本地模块，再用 `build words` 只构建该模块。

- 只有显式 build 会调用 Cargo，产生 bin/plugin.exe 或 bin/plugin、清单、许可证说明和源码摘要。宿主监听可执行文件。修改 .rs 后运行 build，失败时保留上次构建。运行 dev 本身不编译 Rust。
- publish 校验本地模块目录内的输入、产物和平台，生成不可覆盖的目标平台包。发布前请检查第三方许可和系统库要求。SDK 自动收集 Cargo 编译产物对应依赖目录内常见的许可证文件。未自动捆绑外部动态库，不会检查模块目录外的路径依赖或环境变更。
- 发布新版本时更新 rutis.package.json 的 version，重新 build、test 和 publish。应用运行 update 后先在临时副本启动候选，再等待运行中宿主接受。失败保留旧进程、绑定、包和锁文件。发布修复版后再次更新。Rust 换代会创建新实例，持久状态由插件负责。上游服务换代也可能导致依赖方重建。

## 消费端与部署

```powershell
& $r new client
& $r -C client add 'words@^1.0.0'
& $r -C client invoke words.measure '["abc"]'
& $r -C client bundle
```

安装会自动装配服务，解析跨语言依赖。锁文件包含平台、包及程序 SHA-256、Cargo.lock 摘要、协议和 API 版本。安装时不执行包脚本。目录仓库可由 RUTIS_REGISTRY 或 --registry 指定。按目标系统与 CPU 架构分别发布，Linux 还区分 GNU 和 musl。应用部署包只包含 Rust 可执行程序和元数据，不需要源码、Cargo 缓存或仓库。解压后用 `.\run.ps1` 启动。FTLC 宿主内嵌 C++ 编译器。CMake 宿主如有 C++ 源码插件仍需 C++20 编译器。Python 插件需要 Python 3.12+。

## 进程插件 SDK 接口

- 入口为 `serve::<MyPlugin>()`。实现 Plugin 的 define、load、call，以及可选的 event、unload。Definition 的 provide、require、optional、on、schema 同时生成运行时声明和 --rutis-manifest 输出。
- 每个实例独立持有 Rust 状态。保护可变状态，避免持锁跨服务调用。进程 SDK 使用本机回环通道、协议 5 和插件 API 3。单帧上限 16 MiB，入站活跃调用和出站待答请求各限 128 个。工作线程可以并发执行。长任务用 `Context::cancelled` 检查取消，副作用按逆序清理。展开栈的 panic 会变成错误，abort 会终止进程。
- 用 `provide_async` 声明异步方法并实现 `call_async`。用 `ctx.wait` 等待可协作取消的 Future。托管计时器用 `timeout` 和 `interval`，避免阻塞计时线程。用 `call_arguments` 和 `event_arguments` 处理 `Argument`、回调和远程引用，及时释放保留的引用。支持 emit、serial、bail、parallel、waterfall。可对照 [rustlab](rust-sdk/examples/rustlab.rs) 和 [Python 互操作测试](tests/rust_profile.py)。
- SDK 1.1.0 提供[两份能力列表](rust-sdk/src/lib.rs)。用 `Definition::needs` 在发现阶段拒绝不兼容的运行方式。名为 lab 的原生插件声明依赖 callbacks 时得到 `lab: callbacks: unsupported by native Rust ABI 1, publish as a Rust process plugin`。远程运行可将进程插件部署到已有节点。此 SDK 不提供 WebSocket 直连或旧 Rust 动态库 ABI。

| 能力 | 进程插件 | 原生 ABI 1 |
| --- | --- | --- |
| 必需及可选依赖、同步调用、事件、waterfall、取消 | 支持 | 支持 |
| 异步方法、托管计时器、十种带标签值、具名错误、回调与远程对象 | 支持 | 不支持 |
| 版本替换时由宿主管理的迁移 | 不支持 | 支持显式 JSON 快照 |
| 崩溃范围 | 独立进程 | 与宿主共享 |
