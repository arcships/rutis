# C++ 底座的内核与换代边界

[English](design-cpp-core-2026-12-30.en.md)

> 本文保留当时的基线。使用这些结果前请核对[当前范围与验收方法](design-cpp-transition-2026-12-31.md)。

**状态**　2026-12-30，设计草案，原型已实现。**议题**　[#1522](https://github.com/arcships/rutis/issues/1522) 及 #1523、#1524、#1525，代码在 [PR #1526](https://github.com/arcships/rutis/pull/1526)。

## 决策

在实验版中保留独立 C++ Core。宿主、编译器和 SDK 都可替换。正式版继续以 Rust Core 为唯一生命周期实现，遵循[设计原则第七节](design-philosophy.md)。**不发布两个并列的正式内核。**

动机是让应用在不构建 Rust 的情况下，直接嵌入静态库，在同一进程中控制原生模块的最后一次写入、快照交接和卸载。现有 `rutis-ffi` / `rutis-ops` 已能启动宿主、调用服务、重载配置，适合只要这些能力的应用。它们目前没有向 C++ 调用方开放与 `NativeModule` 对应的候选生命周期、按实例取快照及提交前回调。扩展 FFI 仍可行。使用 FTLC 编译一个插件本身不要求重写内核。也不把 FTLC、抢占调度或自动对象图迁移设为嵌入条件。

## 开发者看到什么

### 插件作者

[可运行工程](../cpp/examples/modules/rutis.json)有 Python 的 [welcome](../cpp/examples/modules/welcome.py)、C++ 的 [counter](../cpp/examples/modules/counter/plugin.cpp) 和 [audit](../cpp/examples/modules/audit/plugin.cpp)。在工程副本中执行 `rutis-host invoke welcome.read '[]'` 输出 `1`。在同一个运行中的宿主里，保持 `counter.next` 的签名，把 [v2](../cpp/examples/modules/updates/counter-v2.cpp) 覆盖到 `counter/plugin.cpp`。初始为 0，已提交两笔时，新版读取 `ctx.previous_version()`，用 `ctx.save(record)` 提交转换。调用 `counter.details` 返回 `{"count":2,"label":"requests"}`。服务声明、读旧版本和拒绝升级都在普通源码里。

### 组装者与 agent

用 `rutis-host run --stdio --wait-ready`，等第一条成功响应。以下是控制台逐行输入和输出。两次输入各自对应一次独立的错误编辑。恢复合法数组、给每行唯一 ID 后重试。

```text
{"op":"reload"}
rutis> {"error":"rows must be an array","ok":false}
{"op":"reload"}
rutis> {"error":"duplicate row: counter","ok":false}
```

第一条在配置层失败，第二条定位到 `counter`。用 `{"op":"inspect"}` 读取 `graph.welcome.bindings.counter.owner`、行的 `generation` 和 `modules.counter.backend`。再发 `{"op":"call","target":"welcome.read"}` 验证服务。控制接口只报告运行事实，源码可用任意编辑器修改。

### 宿主嵌入者

`Host::load(file, {"counter"})` 返回时新绑定已可见。失败时检查异常的 `what()`。stdio 将同一个文本放到 `error`，没有独立数字错误码。

| 条件 | 原文 | 恢复 |
| --- | --- | --- |
| counter 仍有写入 | `counter: state busy, retry reload` | 等这一代工作结束，再取最新快照重试。开发模式会退避重试 |
| counter 的候选在保存后主动拒绝 | `counter: migration rejected` | 修正迁移函数再提交，旧值与绑定仍可用 |

[换代测试](../cpp/tests/modules.py)先让 `counter.next` 在写入前等待，再发起升级。释放后旧请求提交 1。故意拒绝新候选后，Python 仍能读到 2。修复后只重建 counter 与 welcome，保留 audit。成功输出如下。

```text
PASS busy counter, rejection, retry, count=3 audit=3, restart count=0
```

### 部署者

[预编译 Rust 包](../cpp/rust.md)按平台分发。正常调用 `reader.read` 在新进程返回 `0`。配置 `rust-native:other` 后调用 `rutis-host invoke other.pid '[]'`，以下两种错误都退出 1。第一种需安装目标平台产物，第二种需由作者使用匹配 SDK 重新导出入口。

```text
rutis-host: missing native Rust plugin: other, run build or install
rutis-host: missing rutis_native_v1
```

## 分层与运行规则

| 调用方向 | 最小接口及所有权 |
| --- | --- |
| 应用 → [Host](../cpp/include/rutis/host.hpp) → [Core](../cpp/include/rutis/core.hpp) | 应用创建 Host，所有者驱动 `load / poll / call_async / inspect / shutdown`。另一线程可请求 `request_stop`。配置、路径、会话和节点由宿主解析。只嵌入内核可直接提交 Plugin 集合，使用 `reconcile_transactional / poll / call_async / inspect / request_stop` |
| Host → [RuntimeRegistry](../cpp/include/rutis/runtime.hpp) → 适配器 | 按前缀注册 `add`，返回 RuntimePlan 的进程命令或 `instantiate`。原生实现给出声明、apply、状态版本和后端。新增包来源走安装器，新增编译器走模块装载器 |
| 插件 → Context → 服务 | 只依赖服务名和方法。所有者串行提交图变更，工作线程可并行执行不同实例。一个实例的可变状态只有一个写入者。避免在同步调用链上反向等待同一运行时。取消是协作式的，超时不证明原生工作已停止 |

1. Core 根据声明、实际绑定与传入的刷新集合计算依赖闭包。普通源码方式即使只改函数体也按模块换代，不承诺仅换函数。契约变更必须重新校验依赖方。常驻函数替换只在实验编译器支持的子集生效。
2. 同一状态族只有旧工作和队列都空闲后才开始交接。每个实例独立持有已提交的值。候选读取版本与显式快照，成功后发布新绑定，失败丢弃候选。已经发出的事件、网络请求和外部写入不可撤销。代次失效后不能继续使用借用的帧、指针或回调。最后一个持有代码的闭包清理后才释放库。
3. 安装器持有本地编辑锁，先验证冷启动，再等待参与宿主确认。原子替换 `rutis.lock` 决定中断恢复方向。这个提交点保护包、清单、配置及锁文件。业务数据跨重启需单独持久化。原子替换要求同一文件系统。跨机器没有全局提交。
4. 两种 Rust 模式都用目标平台产物。只有可信的 `rust-native:` 使用版本化 C 帧和显式值快照。可捕获的 panic 会放弃暂存写入。库作者必须先收回线程、回调、线程局部析构器和外部资源。崩溃、abort、永不返回的调用需要进程隔离。远端保留服务调用与断连撤销，不能假设指针共享、跨节点快照或恰好一次投递。

## 同一输入的实测

每格是墙钟毫秒 / 进程树采样峰值 MiB。构建各一次，运行按轮换顺序各三次，列出中位耗时与最高采样值。首次启动分别为 2414.5、2281.5 和 1953.4 ms，不能用中位数推断首次启动上限。

| 路径 | 干净构建 | 改一处内核报错再构建 | 预编译启动至首次验证 | 改 Python 插件至验证 | 重启至验证 |
| --- | ---: | ---: | ---: | ---: | ---: |
| Rust FFI | 64094.0 / 2752.7 | 7832.9 / 2727.9 | 464.5 / 76.0 | 30.2 / 76.8 | 343.0 / 78.8 |
| CMake + GCC | 14297.6 / 1653.8 | 5687.8 / 490.7 | 253.9 / 64.4 | 251.7 / 93.6 | 255.4 / 66.1 |
| FTLC | 6669.4 / 1721.1 | 2800.9 / 1686.5 | 282.2 / 63.3 | 252.3 / 90.9 | 254.2 / 62.3 |

[原始数据](../cpp/bench/core-comparison.windows.json)来自 `8758352b`，Windows 11 x64，Core Ultra X7 358H，Python 3.14.10，psutil 7.2.2。仓库根目录使用干净 Git 索引，准备本地 Cargo 缓存、Rust 1.100.1、CMake 4.4.4、Ninja、MinGW GCC 16.2、OpenSSL 和 [FTLC 0.4.27 及匹配源码](../cpp/README.md)。设置 `OPENSSL_ROOT_DIR`、`FTLC` 与 `FTLC_SOURCE`。输出目录须为新路径。

```powershell
python -B cpp/bench/core_compare.py target/core-run
python -B cpp/bench/host_compare.py target/core-run
```

构建使用 4 路并行，分别产出 Cargo dev DLL、CMake Debug 宿主和 FTLC -O0 宿主。CMake 配置另耗 1291.6 ms。编辑成本包含编译与链接，FTLC 普通构建重编整个宿主。运行时从 PATH 移除编译器，Rust 用 Python 内嵌 FFI，C++ 用 stdio 子进程。约每 10 ms 采样一次，进程树包含驱动与 Python 工作进程，可能重复计算共享页。工具、调试信息与进程拓扑不同，数据只代表这些实际路径。

三条路径都从 welcome 读到 1。等待中的请求跨过错误配置拒绝后返回 42，旧服务读到 2。把整数实现换成记录实现时，测试在没有并发写入的情况下显式传入 seed 2，读到 3，审计计数 3。重启后恢复配置里的 2，首次读取返回 3，审计计数 1。原生快照另由上面的写入测试验证。相同重复行在 Rust FFI 被接受，C++ 拒绝。C++ 的内核构建更快，Python 编辑时多出一个过渡进程，验证明显更慢。不能据此宣布完全兼容或普遍提速。

## 兼容与验收

常规发布、旧协议和持久化格式不变，现有用户无需迁移。原 Rust 宿主动态库需按新 SDK 重新构建，错误平台、入口、模块名和未知状态版本均拒绝。跨平台以实际跑过的目标为限。

- #1522 用上述对照、[承诺索引](../cpp/bench/guarantees.md)及[独立嵌入示例](../cpp/examples/extension/main.cpp)评审。新增共同保证必须给出同输入回归或记录差异。正式替换须先消除差异或批准显式兼容变更，并修订设计原则。
- #1523 以 [FTLC 干净构建与解包测试](../cpp/reproduce_ftlc.py)为准。专用前端、调度、自动迁移探索不进入公共契约。
- #1524 的[故障注入](../cpp/tests/upgrade.py)验证多宿主、冷启动、拒绝、超时及提交中断后的磁盘恢复。
- #1525 的[混合插件测试](../cpp/tests/rust_mixed.py)核对宿主和子进程 PID、反复迁移、租户隔离、映射及临时文件的释放。帧布局与操作编号由两端分别检查。
