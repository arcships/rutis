# Rutis C++ 底座的交付边界与切换验收

[English](design-cpp-transition-2026-12-31.en.md)

Status: 候选实现已落地，默认版本切换待评审。2026-12-31

Issue: [#1528](https://github.com/arcships/rutis/issues/1528) · [#1552](https://github.com/arcships/rutis/issues/1552) · [#1553](https://github.com/arcships/rutis/issues/1553) · [#1475](https://github.com/arcships/rutis/issues/1475) · [#663](https://github.com/arcships/rutis/issues/663) · [#183](https://github.com/arcships/rutis/issues/183)

## 现状

[架构审计](../cpp/bench/architecture-audit.md)复现了 9 处项目准入差异，接口冒烟测试全部通过时仍会发生。插件作者还需要知道谁承担编译成本，部署者需要知道失败后究竟运行哪一版。这个候选版让应用、命令行与语言绑定都复用 C++ 生命周期。正式版入口继续指向 Rust，直至全部切换条件通过。

## 开发者看到什么

以下[逐字测试](../cpp/tests/transcripts.py)使用临时项目、空目录仓库和一套配套 SDK。示例中的 `$` 是命令提示符。成功输出到标准输出，命令失败输出到标准错误，退出码为 1。

### 插件作者

在 SDK 根目录使用 Python 3.12+，选择包含源码模块与 Python 适配器的宿主。示例在同一项目上依次执行。

```console
$ python tools/rutis.py new demo
created demo (app)
$ python tools/rutis.py -C demo plugin counter
created cpp:counter
$ python tools/rutis.py -C demo test
PASS counter.json:1 counter.value
$ python tools/rutis.py -C demo invoke counter.next
1
$ python tools/rutis.py -C demo plugin counter
rutis: name already in use: counter
$ python tools/rutis.py -C demo plugin helper --lang py
created py:helper
```

第二次创建和已有的 counter 冲突，配置与原行不变。继续编辑 counter/plugin.cpp，或为新插件选另一名字。只需了解项目和插件名。计数器由[模板和测试](../cpp/tests/workflow.py)提供。

### 组装者

将[示例目录](../cpp/examples/local)作为 local 放在当前目录，确保 SDK 的 bin 在 PATH 中，`RUTIS_PYTHON_PATH` 指向 SDK 的 python 目录。配置中的 greeter 行提供 greeter.hello。

```console
$ rutis-host invoke greeter.hello '["Ada"]' local/rutis.json
"Hello, Ada!"
$ rutis-host invoke greeter.missing '[]' local/rutis.json
rutis-host: greeter has no method missing
$ rutis-host types missing.json
rutis-host: types: cannot open missing.json
$ rutis-host status local --timeout 1
rutis-host: no running host for this project and user
```

missing 是调用者写错的方法名，换成 hello 即可，greeter 行保持可用。类型导出失败时指定已有的契约文件。后两个错误都属于项目，未记在插件行上。`invoke` 启动一次性实例。要查询常驻进程，先在另一终端执行 `rutis-host run local/rutis.json`，再查同一路径。新增概念只有运行中的宿主身份。

### 宿主开发者

只运行预链接 C++ 时参考[最小示例](../cpp/examples/core/main.cpp)。生产者注册服务与清理回调，根关闭后打印

```text
answer=42 cleaned=1
```

使用应用绑定时，按下文指定动态库及 Python 模块目录。下列代码注册受信的宿主服务。应用与插件共享同一份方法表。

```python
from rutis.host import Host, RutisFFIError

with Host.start(config={"id": "demo", "rows": []}) as host:
    host.register_service("echo", lambda method, data: b"handled " + data, methods=["ping"])
    print(host.call("echo", "ping", [7]))
    try:
        host.call("echo", "missing")
    except RutisFFIError as error:
        print(error.code, str(error))
```

```text
handled 7
3002 [3002 no_method] echo has no method missing
```

3002 表示目标存在但方法未注册。改成 ping，或更新声明与实现。错误返回本次调用，不把宿主服务标成失败行。嵌入者需要管理宿主句柄的生命期，并在回调返回前用完借入的缓冲区。

### 部署者

继续使用 demo 和空目录仓库。

```console
$ python tools/rutis.py -C demo verify
verified rutis.lock
$ python tools/rutis.py -C demo add absent@1.0.0
rutis: no compatible package: absent (1.0.0)
$ python tools/rutis.py -C demo verify
verified rutis.lock
```

找不到版本时检查目录仓库及版本约束，先发布匹配版本再安装。失败没有产生 absent 行，已有锁文件仍可验证。部署时保留锁和内容快照。恢复无需学习包管理器内部的日志格式。

## 决策与边界

| 交付物 | 默认值与承担的职责 | 选择原因 |
| --- | --- | --- |
| [rutis::core](../cpp/include/rutis/core.hpp) | C++20、线程库。值、依赖、注册、代次、清理与原生调用。只选它时设 `RUTIS_BUILD_HOST=OFF` | 小型应用可以只链接预编译服务。网络、解释器和编译器依赖会抬高每个消费者的成本 |
| [rutis::host](../cpp/include/rutis/host.hpp) 与 rutis-host | 默认构建。项目装载、实例、会话、总线、路由和进程。CLI 调用同一 Host | 宿主负责外部资源。让插件或每种语言各自处理生命周期，会使失败行为分叉 |
| [进程适配器](../cpp/include/rutis/extension.hpp) | PYTHON、NODE、BUN、GO、SWIFT、RUST 各由同名 `RUTIS_` 选项控制，默认启用注册。NODES 默认启用并依赖 OpenSSL | 按需启动可以保留包生态。共享进程内的行仍共担故障，隔离需求高时选择 per_row |
| 源码、原生库与开发工具 | SOURCE_MODULES、RUST_NATIVE 和 INSTALL_TOOLS 默认开启，可独立关闭。小型发行包关闭不用的能力 | 允许加载某类插件不要求启动时编译。原生库崩溃会终止宿主 |
| 应用绑定与内嵌引擎 | FFI 与 EMBEDDED_PACKAGES 默认关闭。前者为应用加载宿主，后者用独立宿主加载标准 CPython 与 libnode | 两种嵌入方向的依赖和故障范围不同。内嵌引擎只用于受信的 Windows x64 场景，跨堆引用闭环在写入前拒绝 |
| [FTLC 开发构建](../cpp/README.md) | 另行构建的 Windows 工具。模块链接与项目函数热更分别验收 | 源码子集和受影响目标必须可解析。不能据此承诺任意 C++、原生对象搬迁或硬实时调度 |

[已归档](../cpp/archive/README.md)的定制 GC、透明抢占与固定函数演示可以独立恢复。它们的构建与维护成本、停顿和平台限制超出了常规交付范围。保留回归输入，正式包不包含这些引擎补丁。

### 行为规则

1. 消费者先停。每代只撤回自己的服务和监听器。显式释放与关闭共用一次清理结果，后注册的清理先执行。严格读取或检查被拒时等待满足条件的依赖。普通执行错误保持失败，必需依赖换代才触发对应重试。
2. `Core` 与 `Host` 的业务调用默认不限时，`set_call_timeout` 传零可恢复。启动问候默认 30 秒，调试可设零。排队时取消可防止执行，在途超时可能已经产生副作用。会话断开与控制端超时都不重放。同步等待环返回 `SyncWaitCycle`。原生任务需要配合取消，外部阻塞库放入独立进程。
3. 关闭预算默认 10 秒，`--shutdown-timeout` 按秒设置。先停止准入再卸行，清理期间已登记的上下文可在卸载应答前发出事件。嵌入者读取 `shutdown_report` 的 clean 和 unfinished。命令行正常退出 0，失败 1，关闭超限 2。卡在启动或调用时可见 `rutis-host: shutdown timed out during startup, call or cleanup`。外部进程、网络与磁盘副作用不能靠撤销内存操作恢复。
4. 先做只读 `normalize`。随后 `check` 可执行模块导入，不能对不可信项目运行。重复或缺失行 ID 在普通模式警告并跳过有问题的行，`--strict` 拒绝。检查所有未使用的运行时选项。在持久化前验证每个激活副本、表达式和配置层。变更以末次读到的文件为前提。父实例关闭时关闭其子树。每个实例有独立的 with、作用域与父级服务回退。
5. 业务热更、开发者本地编辑和包升级的恢复对象不同。开发者的坏文件保留在原处，`status.last_reload` 记录拒绝阶段与错误，`active_versions` 标识生效版本。修复成功后消除拒绝标记。包升级在锁提交前失败会恢复安装树和项目绑定，恢复失败时报告 `RollbackFailed` 和两处错误。按[恢复指南](../cpp/packages.md)保留备份。运行时选项与项目身份变化需要重启。
6. 每个 Host 由所有者线程驱动 `poll`。跨线程经过应用绑定的有界队列。回调回到调用线程，禁止的重入返回 3005。用 `Context::caller()` 的行、作用域和代次判断调用归属。默认允许未声明的动态服务，收紧边界时设置 `RuntimePolicy::undeclared` 为 refuse 或 allow_list，并为节点配置导入规则。受信进程内代码拥有宿主权限。进程隔离主要保护可用性。
7. 观测默认 off。metrics 只聚合，sampled 最多留 64 条。可选的 source_map 记录注册点，默认隐藏路径和载荷。更改观测模式需重启。读取 `inspect` 和 `diagnostics` 时区分当前服务与最后一次失败。

### 协议与语言范围

macOS 上每个非交互式子运行时会多一个 `/bin/sh` 进程，负责等待宿主持有的管道关闭。它是独立进程组的组长，只执行固定命令。宿主异常退出后，即使插件卡在同步调用里，组长也能终止整个组。正常退出时宿主回收组长。交互式调试和清单探测不使用这个辅助进程。

协议 5 在加载前拒绝旧版 2、4。升级控制端、节点和运行时后再连接。会话断开时旧句柄失效，重连后按名取服务。服务和事件按同一代次匹配。`rows.default-scope` 仅在对端声明该能力时传送作用域回退。旧对端需要在装载时声明作用域内要提供的服务。传输能力取沿途交集。常规单帧上限 16 MiB，协商 chunked 后默认重组上限 256 MiB，可用 `RUTIS_MAX_TRANSFER` 限制。进程 Rust SDK 的独立实现上限见[Rust 指南](../cpp/rust.md)。

| 参与者 | 本次可复跑的覆盖 | 有意保留的限制 |
| --- | --- | --- |
| Python、Node 叶子与 Cordis、Bun | 进程调用、五种事件、依赖、热重读。Python 和 Node 各有 11 个带标签值正反样本，Bun 复用 JS 样本 | 托管计时器约束只及叶子 API，Cordis 原生计时器独立。不能同步等待依赖事件循环的 Promise |
| Go、Swift | 二进制声明、按需启动、空闲退出与 eager。各有 7 个带标签值样本 | 在可信目录中发现。共享名、动态公布与权限按会话校验 |
| Kotlin | JVM 设备端、通道与嵌入客户端，7 个带标签值样本 | 通过应用或远端运行。桌面进程无法代替真机的后台与恢复测试 |
| Rust | 进程插件支持十种带标签值、代理、回调、异步、五种事件与托管计时器。原生 ABI 1 支持显式状态快照 | 原生能力不同，使用 `Definition::needs` 预检。两种预编译包均按目标发布 |
| C++ | 核心值、注册表、会话中转与事件。标准宿主支持预链接与可选源码模块 | 预链接 C++ API 需要相同工具链。引用不是可持久化的 JSON |

值标签为 date、time、instant、datetime、bigint、bytes、decimal、uuid、map、set。数字键与文本键分别保留。接收语言会合并键或成员时拒绝该次交付并撤回本批新授权。各语言实际样本见 [weather](../crates/rutis-bridge/src/runtime/testing/weather.expected.json)、[跨节点回归](../cpp/tests/wire_values.py)和[设备测试](../cpp/ffi/tests/device.py)。[事件矩阵](../cpp/tests/event_grid.py)在七类 SDK 参与者的 49 个有序组合中按原位置运行适用用例，覆盖 92 个不同案例。

## 兼容、安装与迁移

### CMake 和应用绑定

普通构建需要 CMake 3.22+、C++20、线程和启用节点时的 OpenSSL。Windows 使用匹配架构的构建工具终端。在仓库根目录执行

```sh
cmake -S . -B target/cpp -DCMAKE_BUILD_TYPE=Release -DRUTIS_FFI=ON
cmake --build target/cpp --config Release --parallel 3
cmake --install target/cpp --config Release --prefix target/rutis-cpp
```

Node 应用还需在配置时传 `-DRUTIS_NODE_HEADERS=.../include/node`。Windows 另传 `-DRUTIS_NODE_IMPORT=.../node.lib`。节点 TLS 在 Windows 需要匹配的运行库和许可，见[构建说明](../cpp/README.md)。保持整个安装前缀一致，替换前退出旧应用。Windows 加入 bin 到 PATH。Unix 配置 lib 搜索路径。不同实现的句柄、缓冲区和回调不可混用。

| 应用 | 旧项目改法 |
| --- | --- |
| Python | 将 SDK 的 python 目录加入 PYTHONPATH，设置 RUTIS_FFI_LIB 为 bin/rutis_ffi.dll、lib/librutis_ffi.so 或 lib/librutis_ffi.dylib 的绝对路径。见 [client.py](../cpp/ffi/tests/apps/client.py) |
| Node | 将 RUTIS_NAPI_ADDON 指向同目录的 rutis_napi.node。使用 share/rutis/bindings/node/rutis-host/src/ops-client.mjs。需启动 Node 插件时到 bindings/node/rutis-runtime 执行 npm ci --omit=dev --ignore-scripts。见 [client.mjs](../cpp/ffi/tests/apps/client.mjs) |
| Bun | 使用 bindings/bun/src/host.ts 与 RUTIS_FFI_LIB。Windows 将 rutis_bun_ffi.dll 与主库放在一起。声明服务时列出方法 |
| Go | 使用 bindings/go 的 host 包，开启 CGO_ENABLED=1。CGO_CFLAGS 指向安装前缀的 include，CGO_LDFLAGS 指向 lib，用 `go build -tags rutis_cpp`。见 [client.go](../cpp/ffi/tests/apps/client.go) |
| Swift | Swift 6 编译 bindings/swift/RutisHost，传入 `-I bindings/swift/CRutisFFI/include`，链接 RutisHost 并指定 RUTIS_FFI_LIB。见 [client.swift](../cpp/ffi/tests/apps/client.swift) |
| Kotlin | 用 JVM 17、serialization 插件、协程和 JNA 编译 bindings/kotlin。加载 RUTIS_FFI_LIB。见 [Client.kt](../cpp/ffi/tests/apps/Client.kt) 与[验证依赖](../cpp/ffi/tests/kotlin.lock.json) |

这里的 bindings 指 share/rutis/bindings。用 `python -B cpp/ffi/tests/matrix.py target/rutis-cpp --kotlin-cache target/kotlin-deps --fetch-kotlin --report target/bindings.json` 进行六种客户端验证。首次取包需网络，缓存命中后去掉 --fetch-kotlin。可在安装前缀后列出子集，子集不会被记作六端通过。应用变更需同步更新客户端。旧 Rust 插件进程只通过协商后的协议交互。旧 Rust 源 API 的使用者将装配迁到 Host 与插件声明。旧原生 dylib 需要重新构建为[进程或受信原生包](../cpp/rust.md)，无法直接加载。

### 嵌入接口对照

[C 头文件](../crates/rutis-ffi/include/rutis_ffi.h)与[操作清单](../crates/rutis-ops/manifest.json)是唯一接口来源。33 个导出的公共前缀为 rutis_。表中列出完整后缀。测试同时核对符号与 22 种实际操作。每个向调用者转移的句柄和返回缓冲区都由相同库释放一次，绑定负责通常的归还。

| 代码 | 导出后缀或操作 | 回归 |
| --- | --- | --- |
| [abi](../cpp/ffi/abi.cpp) | abi_version, manifest_json, call, abort, drop, handle_finalizer, bytes_alloc, bytes_alloc_into, bytes_free, bytes_free_ptr, free_string, error_code, error_message, error_json, error_free | [ABI 与清单](../cpp/ffi/tests/abi.py) |
| [stream](../cpp/ffi/stream.cpp) | stream, stream_open, stream_next, stream_free | [订阅、取消与溢出](../cpp/ffi/tests/lifecycle.py) |
| [channels](../cpp/ffi/channels.cpp) | channel_send, channel_send_batch, channel_recv, channel_recv_into, channel_recv_batch, channel_try_recv_batch | [跨进程句柄和环形缓冲](../cpp/ffi/tests/channel_process.py) |
| [fast](../cpp/ffi/fast.cpp) | fast_on_sync, fast_off, fast_bail_into, fast_emit, fast_service_register, fast_service_register_methods, fast_service_unregister, fast_service_call_into | [客户端](../cpp/ffi/tests/matrix.py)与[应用层](../cpp/ffi/application.cpp) |
| [operations](../cpp/ffi/operations.cpp) | system.ping, abort.create/cancel, handle.drop, channel.close/memoryPair/shmAttach/shmCreate/shmPair, host.call/check/diagnostics/edit/entries/openChannel/reconcile/reload/shutdown/start/status/waitReady/watch | [条目](../cpp/ffi/tests/entries.py)、[本地运行时](../cpp/ffi/tests/local_runtime.py)和 ABI 测试 |

### 命令与切换顺序

| 目的 | 候选版入口与副作用 |
| --- | --- |
| 一次性调用、常驻调用 | `rutis-host invoke service.method '[1]'` 新建实例。`rutis-host call --config PATH service.method 1` 使用运行中的同一实例，支持 --pid。选择有状态调用前先核对 status |
| 项目检查与变更 | `normalize` 只读配置，`compose` 合成层，`check --strict` 预检。`run --watch-config` 等待 500 ms 稳定窗口，Unix SIGUSR1 请求重读，SIGHUP 请求退出 |
| 观察 | `status PATH --json` 查看快照，`watch PATH --json` 订阅变化。客户端须与宿主同一用户。--timeout 按秒，控制帧限 1 MiB。--stdio 只供启动该实例的控制方 |
| 开发与测试 | `dev DIR --debug` 可接 Python pdb、Node/Bun inspector 或 Go Delve。pdb 不与 --stdio 同用。`test PLUGIN --channel CHANNEL` 使用独立测试宿主。`types DIR -o api.d.ts --python api.py` 从[契约](../cpp/examples/contracts)生成类型，--against 核对实际服务 |
| 项目管理 | 用 `python tools/rutis.py` 执行原来的 new、add、remove、upgrade 任务。setup 准备 JS 运行器，build 仅构建本地编译型插件，bundle 在解压副本上验证。详见[包指南](../cpp/packages.md) |

1. 保留旧分发包、原始项目、语言锁、凭据配置与业务数据快照。先用旧宿主记录服务结果、数据路径和关闭后的状态。禁止两个版本同时写业务数据。
2. 在独立目录安装候选版。先 normalize 和 check。旧 installed.from 项目用 `python tools/rutis.py -C old migrate ../candidate`，缺少确切版本时加 --pin。验证 rutis.migration.json。对 Cordis YAML 用 `import-cordis` 转换到待审核的新文件，另装 PyYAML。表达式执行由宿主提供的求值器负责。
3. 在副本上执行 verify、install --frozen，启动新版本，核对进程树、依赖、双向调用、热更和清理。开发者直接修改源码。无需登记函数，修改其他语言不会触发 Cargo。重启不会恢复未持久化的内存快照。
4. 若候选版有错，关闭候选宿主，恢复独立数据备份，切回旧启动路径、原目录和原锁。核对同一次业务调用与清理数。只删除本次创建的独立安装前缀。若已发生业务写入，先由业务方执行其数据回退策略。
5. [锁定项目演练](../cpp/tests/cutover.py)包含 Rust 旧宿主与 Node、Python、semver。初始、迁移、故障后回退及离线冷启动的结果均为 42，随后编辑 Python 得 43，预编译 Rust 进程保持原 PID。该样本不能代表所有下游数据格式。

## 实施与发布条件

按[核对清单 #1528](https://github.com/arcships/rutis/issues/1528)维护下表。每行以主要回归为起点，详细检查见[承诺表](../cpp/bench/guarantees.md)。本表列的是验证入口，工单的验收结论以实际证据和评审为准。

| 工单 | 验收对象 | 主要回归 |
| --- | --- | --- |
| [#1529](https://github.com/arcships/rutis/issues/1529) | 代次与关闭 | [lifetime.cpp](../cpp/tests/lifetime.cpp) |
| [#1530](https://github.com/arcships/rutis/issues/1530) | 失败重试与撤回 | [event_frames.py](../cpp/tests/event_frames.py) |
| [#1531](https://github.com/arcships/rutis/issues/1531) | 调用等待与取消 | [interop.cpp](../cpp/tests/interop.cpp) |
| [#1532](https://github.com/arcships/rutis/issues/1532) | 监听器撤回与清理 | [event_frames.py](../cpp/tests/event_frames.py) |
| [#1533](https://github.com/arcships/rutis/issues/1533) | 事件协议与目录 | [event_matrix.py](../cpp/tests/event_matrix.py) |
| [#1534](https://github.com/arcships/rutis/issues/1534) | 旧协议、接管与断链 | [node_faults.py](../cpp/tests/node_faults.py) |
| [#1535](https://github.com/arcships/rutis/issues/1535) | 配置差异 | [configuration.py](../cpp/tests/configuration.py) |
| [#1536](https://github.com/arcships/rutis/issues/1536) | 编辑与持久化事务 | [configuration.cpp](../cpp/tests/configuration.cpp) |
| [#1537](https://github.com/arcships/rutis/issues/1537) | 重读和版本 | [reload.py](../cpp/tests/reload.py) |
| [#1538](https://github.com/arcships/rutis/issues/1538) | 分组、副本与回收 | [subtrees.cpp](../cpp/tests/subtrees.cpp) |
| [#1539](https://github.com/arcships/rutis/issues/1539) | 进程归属与终止 | [process_tree.py](../cpp/tests/process_tree.py) |
| [#1540](https://github.com/arcships/rutis/issues/1540) | 二进制发现和提供者替换 | [providers.py](../cpp/tests/providers.py) |
| [#1541](https://github.com/arcships/rutis/issues/1541) | 托管任务与 Rust 能力 | [rust_profile.py](../cpp/tests/rust_profile.py) |
| [#1542](https://github.com/arcships/rutis/issues/1542) | 值与引用 | [protocol_values.cpp](../cpp/tests/protocol_values.cpp) |
| [#1543](https://github.com/arcships/rutis/issues/1543) | 自定义通道 | [channels.cpp](../cpp/tests/channels.cpp) |
| [#1544](https://github.com/arcships/rutis/issues/1544) | 应用嵌入 | [matrix.py](../cpp/ffi/tests/matrix.py) |
| [#1545](https://github.com/arcships/rutis/issues/1545) | 调用身份、发布和隔离策略 | [policy.cpp](../cpp/tests/policy.cpp) |
| [#1546](https://github.com/arcships/rutis/issues/1546) | 同用户的常驻管理入口 | [control.py](../cpp/tests/control.py) |
| [#1547](https://github.com/arcships/rutis/issues/1547) | 诊断和观测 | [telemetry.cpp](../cpp/tests/telemetry.cpp) |
| [#1548](https://github.com/arcships/rutis/issues/1548) | 旧配置、分层与补丁 | [patches.py](../cpp/tests/patches.py) |
| [#1549](https://github.com/arcships/rutis/issues/1549) | 生态包、锁与回退 | [ecosystem.py](../cpp/tests/ecosystem.py) |
| [#1550](https://github.com/arcships/rutis/issues/1550) | 开发工具和生成类型 | [contract_types.py](../cpp/tests/contract_types.py) |
| [#1551](https://github.com/arcships/rutis/issues/1551) | 清理位置和负例 | [embedding_output.rs](../crates/rutis/tests/core/embedding_output.rs) |
| [#1552](https://github.com/arcships/rutis/issues/1552) | 承诺与证据 | [acceptance_test.py](../cpp/tests/acceptance_test.py) |
| [#1553](https://github.com/arcships/rutis/issues/1553) | 候选切换与回退 | [cutover.py](../cpp/tests/cutover.py) |

### 哪些渠道仍依赖旧内核

- [发布列车](release.md)和[打包工作流](../.github/workflows/package.yml)仍用 Cargo 构建 GitHub Release 宿主、npm 分平台二进制及 Python 的 maturin wheel。切换前需要从相同候选宿主生成对应包，核对平台动态依赖、许可、签名、安装与卸载。Linux 的 GNU、musl 和 wheel 兼容标签分别判断。
- crates.io 的核心、桥、装载器、类型生成器、旧 SDK 与 dylib 工具链保持旧版本的兼容责任。C++ 分发用 CMake 入口、C 绑定与新插件 SDK。不得向下游暗示旧 Rust API 会随二进制兼容而保留。
- npm 的 JS、Bun 与 PyPI 的 Python 客户端以及 Go 标签、Maven JVM/Android 与 SwiftPM 标签仍由原发布列车负责。语言运行时通过协议接入。应用嵌入时还要显式选择配套动态库，移动端需要相应架构的库和真实设备上的连接、断开、后台与恢复证明。现有桌面设备夹具只覆盖协议。
- 本次不迁移业务命令行、Agent、DSH 或 aimux-llm。它们可作为下游消费者单独验收，不能与底座的验收数字合并。

### 准入判据

```sh
node tools/check-guarantees.mjs --counts --self-test
python -B cpp/acceptance.py target/cpp --tier full --all --out target/evidence
python -B cpp/release_check.py target/evidence --report target/switch-review.json
```

汇总报告用 `evidence_errors` 列出缺失或不匹配的自动化证据，用 `pending_reviews` 列出待人工评审项。前者非空会使 Actions 汇总任务失败。任一列表非空，默认内核切换都保持阻止状态。

[完整流程](../.github/workflows/cpp.yml)还准备了实际 SDK、语言工具、依赖、逐平台消费测试、1,000 轮生存期验证、六种应用绑定、49 组事件与至少一次带锁回退。仅运行上面三条命令无法凑齐所有平台。证据必须匹配同一源版本与被测二进制。Windows x64 需要 MSVC，Linux 与 macOS 各需要 x64 和 arm64。每个平台独立提供 report.json、inventory.json、tests.xml、consumer.json 与 soak.json。至少一个通过的平台还要给出 cutover.json，另核对 bindings.json 和 grid 目录。缺项、跳过、伪造完成行、二进制不符和未决评审都阻止切换。只检查本地材料，不联网推断工单状态。

[机器清单](guarantees.json)区分 41 条核心承诺与 1 条 SDK 保证，记录 Rust 基准 `22289a1c` 与原版部分支持的项目。[已确认保留三处 C++ 行为](https://github.com/arcships/rutis/issues/1537#issuecomment-8295498642)。装载失败保留旧实例与其状态，重读失败保留最近生效的模块，开发模式 apply 失败保持原行运行。依赖“失败即停机”的产品要检查 last_reload 并显式停止或隔离，不能只看进程存活。错误路径分别对应 loader/apply-failure-rolls-back、loader/reload-all-or-nothing 与 host/dev-failed-reload-keeps-old。

调用者用 `last_reload` 查最近一次仍未解决的错误。多个模块或配置同时失败时，`reload_failures` 按时间顺序列出这些错误。修好一处后，其他模块仍在运行旧代码时会保留相应诊断。检查 `active_versions` 和行的 `generation` 判断实际运行的版本。失败后手工改坏的源码仍在磁盘上，冷启动前须修复或还原。需要失败即停止的产品应在检测到失败时停止路由，待版本确认且诊断解除后再恢复。

在[评审记录](../cpp/release-review.json)有空项、差异未批准或证据不全时，检查器以 `BLOCKED C++ default switch` 开头逐项说明原因，退出 1。通过仅表示具备人工评审条件。审核人按 [#1475](https://github.com/arcships/rutis/issues/1475) 检查交付与回退，按 [#183](https://github.com/arcships/rutis/issues/183) 核对回归，并按 [#663](https://github.com/arcships/rutis/issues/663) 复查各角色体验。只有正式决策后才切换唯一默认入口。

### 发行包与下游验收

**发行维护者**在手动运行中取得五个平台的 `cpp-evidence-*`、四份 `unix-*` 和 `dim-switch`。各自解压到 `review/<原工件名>/`，在同一提交执行以下命令。

```sh
python -B cpp/release_check.py review/*/cpp-evidence --delivery review --report switch-review.json
```

缺少交付目录时，报告包含 `portable GNU/musl builds and live Dim switch`。原生平台测试与 Linux 发行构建分别留证。Ubuntu 本机构建供回归对照。发行版 x64 和 ARM64 分别以 glibc 2.17 和 2.28 为基线，两种 CPU 另有 musllinux 1.2 构建。打包前检查 ELF 依赖、搜索路径和符号版本，使用独立的 musl 包名和 npm libc 条件。按目标环境选择对应的一组包。离线消费在全新的 Debian 或 Alpine 容器中运行。macOS 两种架构只允许系统动态库，拒绝额外的运行时搜索路径。Unix 发行构建静态链接校验过源码摘要的 OpenSSL。更新 OpenSSL 需要重新构建，部署方仍需提供可信 CA。Linux 静态链接 GCC 与 C++ 运行库。

**应用维护者**从 `embedding.tar.gz` 取得动态库、头文件、接口清单及许可。核对 `distribution.json` 和消费记录。每个目标保留 `channels.json`、`packages/`、`wheels/`。归档、npm 和 pip 离线安装后均调用 Python 插件得到 42。再用同一被测宿主演练 RC1 升级至 RC2、卸载及项目保留，摘要不符时拒绝打包。演练只使用临时版本号，预览包未经正式签名或发布。

**Dim 维护者**核对 [固定版本](https://github.com/arcships/dim/tree/f6ea5e1414ecf4941f20fdfa0c94aaed5b912035) 的 `dim.json`。测试在临时检出中追加一个测试用例，编译后恢复原文件。真实 App Server 使用测试模型和 SQLite，同一会话的 Python 工具通过外部宿主调用 Dim 的 TypeScript OCR 描述和 Go 终端排空服务。在独立目录中用 npm 更新宿主依赖锁，用离线 `npm ci` 重装候选，回退时还原原锁并重新安装。依次检查旧版 0.26.0、Linux x64 GNU 发行候选、错误模块被拒后恢复旧版、再次冷启旧宿主。验收要求四次结果写入同一时间线，数据库完整，锁文件、生成类型和配置不变，候选摘要与发行包相同。切换范围限外部宿主，App Server 进程内仍使用 Rust。此处不覆盖实际模型推理和移动端。

评审链接须指向本仓库的具体评论。离线检查只校验格式，签收人另行核对作者、内容和候选版本。
