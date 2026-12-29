# C++ 回归证据

[English](guarantees.en.md) · [原版登记表](../../docs/guarantees.md) · [性能实测](framework.md)

在仓库根目录运行 `python -B cpp/build_ftlc.py --test`。每行给出测试文件和可搜索的定位词。运行器检查中英文表格是否跟随原版编号，缺少 SDK 时以测试输出的跳过提示为准。登记表包含 41 条框架承诺，另有一条 SDK 定时器承诺。两条远端承诺由 [remote.py](../tests/remote.py) 覆盖。使用真实进程和回环网络，设备应用用协议客户端模拟。

每行只说明验证过的行为。原版覆盖的全部竞态、历史二进制组合、Cordis Promise、远端路径、各 SDK 和操作系统仍需分开验证。原生事件循环由所有者线程驱动。其他线程可在 apply 期间发出取消，忽略令牌的回调会推迟卸载。这里不涉及 Rust ABI。

| 承诺 | 测试与定位词 | 回归场景 |
| --- | --- | --- |
| `core/D6` | [promises.cpp](../tests/promises.cpp) · `lifecycle` | 提前释放、并发等待同一错误、重启后重新计数 |
| `core/D7` | [promises.cpp](../tests/promises.cpp) · `concurrent_unload` | apply 期间跨线程取消，并发释放共享清理结果，退出后逆序清理 |
| `core/D14` | [core.cpp](../tests/core.cpp) · `lifecycle` | 撤换依赖时使用者先停，无关行继续运行 |
| `core/D21` | [architecture.cpp](../tests/architecture.cpp) · `scopes` | 限定标签与服务代次，另测嵌套回退 |
| `core/D22` | [core.cpp](../tests/core.cpp) · `lifecycle` | 缺依赖时等待，补齐后启动 |
| `core/D28` | [promises.cpp](../tests/promises.cpp) · `lifecycle` | 同一资源归属当前代，提前释放后卸载不重复调用 |
| `core/D30` | [core.cpp](../tests/core.cpp) · `lifecycle` | apply 失败撤回发布，清理抛错被记录 |
| `core/D32` | [promises.cpp](../tests/promises.cpp) · `lifecycle` | 验证失败不取消旧代，另测运行时配置 schema |
| `core/features.errors` | [promises.cpp](../tests/promises.cpp) · `lifecycle` | 丢弃观察句柄后仍执行重启和更新 |
| `core/typed.lost-dependency-pending` | [promises.cpp](../tests/promises.cpp) · `lost` | 门控通过后服务消失，等待重发 |
| `events/lifecycle` | [instances.cpp](../tests/instances.cpp) · `hold` | 异步监听器在卸载时取消并执行 finally |
| `boundary/5.6` | [promises.cpp](../tests/promises.cpp) · `protocol` | 同步等待拒绝路径，未穷举 Cordis Promise 行为 |
| `boundary/5.8` | [promises.cpp](../tests/promises.cpp) · `protocol` | 显式超时发送取消并接受迟到确认 |
| `events/hub-dispatch` | [instances.cpp](../tests/instances.cpp) · `from-python` | 宿主与 Python 双向分发 |
| `events/hub-flat` | [instances.cpp](../tests/instances.cpp) · `flat` | 跨两个实例按事件名投递 |
| `events/hub-lifecycle` | [instances.cpp](../tests/instances.cpp) · `counter-value` | 关闭后无旧监听器 |
| `events/hub-bail` | [instances.cpp](../tests/instances.cpp) · `AsyncListener` | 异步监听器提前拒绝，原生测试同步短路 |
| `events/hub-errors` | [promises.cpp](../tests/promises.cpp) · `ordered errors` | 并行错误图按注册顺序，emit 出错后仍可分发 |
| `events/mode-catalog` | [framework.py](../tests/framework.py) · `strict` | 非法模式、策略、保留名拒绝，另测调用时不匹配 |
| `events/node-links` | [remote.py](../tests/remote.py) · `node_links` | 节点事件、重载与断开 |
| `events/one-bus` | [promises.cpp](../tests/promises.cpp) · `events` | 五种模式、前插、撤回，另有跨进程过滤 |
| `events/old-peer-refused` | [architecture.cpp](../tests/architecture.cpp) · `transport` | 协议 4 握手拒绝 |
| `instance/subtrees.5` | [instances.cpp](../tests/instances.cpp) · `again` | 常驻同级行旁反复开关并检查行和进程数 |
| `bridge/in-flight-call-fails-once` | [promises.cpp](../tests/promises.cpp) · `dead.sent` | 中途断开，无自动重放 |
| `bridge/no-call-on-a-dead-session` | [promises.cpp](../tests/promises.cpp) · `disconnected` | 已断开会话拒绝再次发送 |
| `bridge/grant-rollback` | [promises.cpp](../tests/promises.cpp) · `unsupported` | 编码晚项失败撤销本批两次授权，保留先前授权 |
| `bridge/spawned-processes-own-channel` | [framework.py](../tests/framework.py) · `processes` | 两个宿主和独立 PID，杀死一个不影响另一个 |
| `bridge/sync-wait-cycle-refused` | [promises.cpp](../tests/promises.cpp) · `WaitGraph` | 跨三个运行时的栈等待环，同链回调合法 |
| `loader/edit-dry-run-first` | [instances.cpp](../tests/instances.cpp) · `move_to` | 八类嵌套行操作、越界父组、重名、只读层 |
| `loader/apply-failure-rolls-back` | [architecture.cpp](../tests/architecture.cpp) · `transaction` | 构造或提交失败恢复旧实例和服务 |
| `loader/rows-gate-on-services` | [instances.cpp](../tests/instances.cpp) · `native-type` | 本地类型名豁免，未注册共享名等待 |
| `loader/services-by-name` | [host.py](../tests/host.py) · `reader.now` | Python、Node、Go 按名调用，另有 C++ 嵌入 |
| `loader/row-unload-leaves-nothing` | [host.py](../tests/host.py) · `manager.remove` | 删除后服务与落盘行消失 |
| `loader/reload-all-or-nothing` | [versions.cpp](../tests/versions.cpp) · `version1` | 版本切换、失败回滚与外部文件冲突 |
| `loader/instance-edits-all-or-none` | [instances.cpp](../tests/instances.cpp) · `second instance rejected` | 第二个候选失败时两份旧状态和磁盘原文保留 |
| `loader/instance-close-leaves-nothing` | [instances.cpp](../tests/instances.cpp) · `cascade close` | 关闭父实例连带清理子实例，兄弟独立存活 |
| `loader/remote-runtime-lease` | [remote.py](../tests/remote.py) · `runtime_lease` | Python 运行时、接管与断开 |
| `host/stop-on-signal` | [framework.py](../tests/framework.py) · `CTRL_BREAK_EVENT` | Ctrl-Break 清理一次，阻塞时超时退出 2 |
| `host/killed-host-leaves-no-runtimes` | [framework.py](../tests/framework.py) · `gone` | 强杀本测试启动的宿主并等待 Python 退出 |
| `host/dev-failed-reload-keeps-old` | [framework.py](../tests/framework.py) · `syntax error here` | Python 导入失败保旧，修复后生效 |
| `host/reload-config` | [framework.py](../tests/framework.py) · `runtimes` | 身份、格式和运行时需重启的变更拒绝，另测自动监听 |
| `sdk/managed-timers` | [promises.cpp](../tests/promises.cpp) · `timers` | 额外检查原生一次性、周期、自取消和异常隔离 |
