# Rutis C++ 源码插件

从零开发项目见[开发命令、SDK、包管理与部署](packages.md)。

安装预编译的 Rust 插件或使用 Cargo 发布插件，见 [Rust 开发与部署](rust.md)。

Windows x64 开发版压缩包包含内嵌 FTLC 的宿主、OpenSSL、C++ 模块头文件和 Python SDK。源码插件在宿主内编译，无需单独安装 ftlc.exe。示例需要 PATH 中的 Python 3.12 或更高版本。请在可信项目上使用。检查插件也会编译和执行声明，原生代码可以访问整个宿主。

## 开发者看到什么

**运行示例** 在压缩包解压目录打开 PowerShell。第一条命令输出 `1`，第二条命令进入持续监听模式。

```powershell
.\run.ps1 invoke welcome.read '[]' example/rutis.json
.\run.ps1 dev example --stdio
```

在仓库中，先运行 `python -B cpp/build_ftlc.py --release --test`。设置 `$env:RUTIS_PYTHON_PATH="$PWD/python/rutis"`，将上述命令中的 `.\run.ps1` 替换为 `.\target\ftlc\release\rutis-host.exe`，将 `example` 替换为 `cpp/examples/modules`。可用 `python -B cpp/package_ftlc.py` 生成本地压缩包，打包脚本会在新目录解压并调用示例。

**插件作者** 每个模块写一个 `void plugin(rutis::Module& ctx)`。参考 counter/plugin.cpp 和 audit/plugin.cpp。配置的 `cpp:counter` 默认解析项目中的 counter/plugin.cpp 或 counter.cpp。`runtimes.cpp.project` 可指定源码根目录。支持双引号引用的项目内头文件，保存它们会重载引用方。请用包含保护宏，避免循环包含。

1. `defining()` 中声明版本、配置 schema、必需或可选服务、方法、事件与定时器。每个运行中的实例独立持有状态。
2. `starting()` 中用 `previous_version()`、`state()` 和 `save()` 初始化或迁移。新实例的旧版本为 0。保存的值必须可序列化，只有成功返回的回调才更新本代快照。
3. `method()`、`event()` 和 `timer()` 处理调用。可用 `call()`、`emit()`、`arg()`、`reply()`。句柄和字符串指针只在本次调用中有效。`fail()` 后应立即返回。
4. `stopping()` 用于收尾。宿主负责撤销服务和监听器、取消定时器、回收旧代码。状态只用于同一模块与实例的事务替换，进程重启不会恢复。更新时旧代还在处理工作的错误为 `counter: state busy, retry reload`，等待调用完成后重新保存。

**宿主使用者** 在 stdio 会话中逐行输入以下命令。第一次返回 `rutis> {"ok":true,"value":1}`。第二次查询的图包含实际绑定、代次、模块文件、后端、调用计数、未完成调用和资源数，不显示状态内容。

```json
{"op":"call","target":"welcome.read"}
{"op":"inspect"}
```

在另一个终端执行 `Copy-Item example/updates/counter-v2.cpp example/counter/plugin.cpp`。等待重载通知，发送 `{"op":"call","target":"counter.details"}`，得到 `rutis> {"ok":true,"value":{"count":1,"label":"requests"}}`。反向覆盖旧版会拒绝降级。恢复新版即可。用 `{"op":"shutdown"}` 退出。

调用较慢的方法时，发送 `{"op":"start","target":"welcome.read"}`，再用返回的票据查询 `{"op":"result","ticket":"1"}`。票据仅限当前会话，完成后读一次即释放。嵌入应用可使用 `Host::call_async`、`Host::poll` 和 `Host::inspect`。自定义 Executor 必须排队后异步执行一次。运行时适配器可返回带 instantiate 的 RuntimePlan 或进程命令，远端节点复用同一组适配器。

## 边界

需要保留环和共享引用时，在定义阶段用 `ctx.graph_field` 声明节点结构。宿主在候选实例启动前按 ID 迁移已保存的图。参见[示例、错误与证明边界](verification/README.md)。

FTLC 路径将模块编译成内存中的原生机器码。模块使用 SDK、普通控制流、局部值、直接调用和字面量。当前内存链接器不支持任意 CRT、外部库、全局数据、异常或完整 STL。`ftlc-native` 候选发行包按模块调用随包的 FTLC 0.6.2，通过临时文件交接机器码，不需要插件动态库。仅 `platform-cxx` 使用 `RUTIS_CXX` 和临时动态库。两个外部编译路径都支持 `RUTIS_COMPILER_TIMEOUT_MS`，取值为 1 到 3600000 的整数，默认 60000。非法值会使编译失败，错误为 `invalid RUTIS_COMPILER_TIMEOUT_MS`。超时会终止编译进程组或作业。只加载可信源码，超时机制无法中断宿主内的任意原生代码。各构建使用相同的插件入口。全量模块替换会重建相关实例。任意对象内存、原生指针、网络和文件副作用不在回滚范围。编译和提交会占用所有者循环，异步请求可保留到后续轮次，更新期间没有无停顿保证。
