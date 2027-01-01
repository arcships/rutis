# C++ 候选版本验收

[English](guarantees.en.md) · [原版承诺](../../docs/guarantees.md) · [机读登记表](../../docs/guarantees.json)

在完整检出中运行 `node tools/check-guarantees.mjs --self-test` 核对登记表。修改 [机读登记表](../../docs/guarantees.json) 后用 `--write` 生成两种语言的统计和以下对应表。登记表中的已验证和部分验证描述原版。

先在构建目录启用测试并完成编译，然后执行 `python -B cpp/acceptance.py build --tier full --all`。默认的 `pr` 组合只跑较小的集合。查看构建目录下 `evidence-full/report.json`、`tests.xml`、`run.log` 和 `inventory.json`。缺测试、断言关闭、跳过、少任何一条完成记录都会阻止对应场景通过。未选中的测试会列为待证。每项承诺都要求在相应平台独立重跑。事件例子沿用原版文件指定的位置，尚未覆盖所有语言的两两组合。

下表给出可执行场景和测试源码。它不代表已有某个平台的发布证明。服务升级后保留旧实例的三处差异仍要复核。没有外部设备的测试记录时，回环链路不能充当移动端验收。

<!-- generated from docs/guarantees.json -->

| 承诺 | 场景 | CTest 测试组 | 复核 |
| --- | --- | --- | --- |
| `core/D6` | 清理恰好一次与共享结果 | [promises](../tests/promises.cpp) · [native-async](../tests/async.cpp) · [lifetime](../tests/lifetime.cpp) | [#1529](https://github.com/arcships/rutis/issues/1529) |
| `core/D7` | 卸载、取消与终态顺序 | [native-async](../tests/async.cpp) · [lifetime](../tests/lifetime.cpp) · [promises](../tests/promises.cpp) · [stop-signals](../tests/signals.py) | [#1529](https://github.com/arcships/rutis/issues/1529) |
| `core/D14` | 按依赖先停消费者再停提供者 | [core](../tests/core.cpp) · [lifetime](../tests/lifetime.cpp) · [subtrees](../tests/subtrees.cpp) | [#1529](https://github.com/arcships/rutis/issues/1529) |
| `core/D21` | 注册代次与作用域隔离 | [architecture](../tests/architecture.cpp) · [subtrees](../tests/subtrees.cpp) · [policy](../tests/policy.cpp) | [#1552](https://github.com/arcships/rutis/issues/1552) |
| `core/D22` | 依赖未就绪先等待 | [core](../tests/core.cpp) · [promises](../tests/promises.cpp) · [lifetime](../tests/lifetime.cpp) | [#1552](https://github.com/arcships/rutis/issues/1552) |
| `core/D28` | 上下文资源归属 | [promises](../tests/promises.cpp) · [instances](../tests/instances.cpp) · [subtrees](../tests/subtrees.cpp) · [policy](../tests/policy.cpp) | [#1529](https://github.com/arcships/rutis/issues/1529) |
| `core/D30` | 异常隔离和错误归属 | [core](../tests/core.cpp) · [promises](../tests/promises.cpp) · [native-async](../tests/async.cpp) · [events-python-python](../tests/event_matrix.py) · [row-errors](../tests/row_errors.py) | [#1529](https://github.com/arcships/rutis/issues/1529) |
| `core/D32` | 配置更新先验证后切换 | [promises](../tests/promises.cpp) · [native-async](../tests/async.cpp) · [configuration-api](../tests/configuration.cpp) · [versions](../tests/versions.cpp) | [#1536](https://github.com/arcships/rutis/issues/1536) |
| `core/features.errors` | 放弃等待不取消更新 | [promises](../tests/promises.cpp) · [native-async](../tests/async.cpp) | [#1552](https://github.com/arcships/rutis/issues/1552) |
| `core/typed.lost-dependency-pending` | 必需依赖在读取前失效 | [lifetime](../tests/lifetime.cpp) · [promises](../tests/promises.cpp) | [#1530](https://github.com/arcships/rutis/issues/1530) |
| `events/lifecycle` | 监听器随根和子树退出 | [instances](../tests/instances.cpp) · [promises](../tests/promises.cpp) · [event-frames](../tests/event_frames.py) · [events-python-python](../tests/event_matrix.py) | [#1532](https://github.com/arcships/rutis/issues/1532) |
| `boundary/5.6` | 同步入口不得等待异步推进 | [cordis](../tests/cordis.py) · [cordis-three](../tests/cordis.py) | [#1531](https://github.com/arcships/rutis/issues/1531) |
| `boundary/5.8` | 事件循环、取消和错误边界 | [lifetime](../tests/lifetime.cpp) · [cordis](../tests/cordis.py) · [row-errors](../tests/row_errors.py) · [promises](../tests/promises.cpp) | [#1531](https://github.com/arcships/rutis/issues/1531) |
| `events/hub-dispatch` | 宿主与运行时双向分发 | [instances](../tests/instances.cpp) · [events-node-python](../tests/event_matrix.py) · [events-python-python](../tests/event_matrix.py) · [events-node-leaf-node](../tests/event_matrix.py) | [#1532](https://github.com/arcships/rutis/issues/1532) |
| `events/hub-flat` | 跨作用域按名投递 | [instances](../tests/instances.cpp) · [events-python-python](../tests/event_matrix.py) · [subtrees](../tests/subtrees.cpp) | [#1552](https://github.com/arcships/rutis/issues/1552) |
| `events/hub-lifecycle` | 卸载时撤销及帧顺序 | [event-frames](../tests/event_frames.py) · [instances](../tests/instances.cpp) · [events-python-python](../tests/event_matrix.py) | [#1532](https://github.com/arcships/rutis/issues/1532) |
| `events/hub-bail` | bail 始终同步 | [events-python-python](../tests/event_matrix.py) · [events-node-python](../tests/event_matrix.py) · [events-python-node-leaf](../tests/event_matrix.py) | [#1533](https://github.com/arcships/rutis/issues/1533) |
| `events/hub-errors` | 聚合错误与单次失败隔离 | [promises](../tests/promises.cpp) · [protocol-values](../tests/protocol_values.cpp) · [wire-node](../tests/wire_values.py) · [events-python-python](../tests/event_matrix.py) · [events-node-python](../tests/event_matrix.py) | [#1533](https://github.com/arcships/rutis/issues/1533) |
| `events/mode-catalog` | 事件目录与插件声明 | [framework](../tests/framework.py) · [event-frames](../tests/event_frames.py) · [cordis](../tests/cordis.py) | [#1533](https://github.com/arcships/rutis/issues/1533) |
| `events/node-links` | 节点监听器跨代宣告 | [node-faults](../tests/node_faults.py) · [remote](../tests/remote.py) · [events-python-python](../tests/event_matrix.py) | [#1534](https://github.com/arcships/rutis/issues/1534) |
| `events/one-bus` | 所有语言共用一套事件行为 | [instances](../tests/instances.cpp) · [event-frames](../tests/event_frames.py) · [events-python-python](../tests/event_matrix.py) · [events-node-python](../tests/event_matrix.py) · [events-python-node-leaf](../tests/event_matrix.py) · [events-node-leaf-node](../tests/event_matrix.py) · [events-go-python](../tests/event_matrix.py) · [events-bun-python](../tests/event_matrix.py) | [#1533](https://github.com/arcships/rutis/issues/1533) |
| `events/old-peer-refused` | 旧端一次明确拒绝 | [node-faults](../tests/node_faults.py) · [architecture](../tests/architecture.cpp) · [channels](../tests/channels.cpp) | [#1534](https://github.com/arcships/rutis/issues/1534) |
| `instance/subtrees.5` | 长寿命根下子树无残留 | [session-soak](../tests/session_soak.py) · [subtrees](../tests/subtrees.cpp) · [instances](../tests/instances.cpp) | [#1538](https://github.com/arcships/rutis/issues/1538) |
| `bridge/in-flight-call-fails-once` | 断线在途调用只失败一次 | [node-faults](../tests/node_faults.py) · [runtime-takeover](../tests/runtime_takeover.py) · [channels](../tests/channels.cpp) | [#1534](https://github.com/arcships/rutis/issues/1534) |
| `bridge/no-call-on-a-dead-session` | 旧会话引用永久失效 | [node-faults](../tests/node_faults.py) · [promises](../tests/promises.cpp) · [channels](../tests/channels.cpp) | [#1534](https://github.com/arcships/rutis/issues/1534) |
| `bridge/grant-rollback` | 失败编码撤销本批授权 | [protocol-values](../tests/protocol_values.cpp) · [promises](../tests/promises.cpp) · [wire-python](../tests/wire_values.py) · [wire-node](../tests/wire_values.py) · [wire-go](../tests/wire_values.py) | [#1552](https://github.com/arcships/rutis/issues/1552) |
| `bridge/spawned-processes-own-channel` | 各进程只持有自己的通道 | [process-python](../tests/process_tree.py) · [process-node](../tests/process_tree.py) · [process-go](../tests/process_tree.py) | [#1539](https://github.com/arcships/rutis/issues/1539) |
| `bridge/sync-wait-cycle-refused` | 同步等待环识别与误拒控制 | [promises](../tests/promises.cpp) · [native-async](../tests/async.cpp) · [cordis](../tests/cordis.py) · [cordis-three](../tests/cordis.py) | [#1531](https://github.com/arcships/rutis/issues/1531) |
| `loader/edit-dry-run-first` | 编辑先预检再写盘 | [configuration-api](../tests/configuration.cpp) · [configuration](../tests/configuration.py) · [instances](../tests/instances.cpp) · [patches](../tests/patches.py) | [#1536](https://github.com/arcships/rutis/issues/1536) |
| `loader/apply-failure-rolls-back` | 应用失败恢复可编辑层 | [versions](../tests/versions.cpp) · [subtrees](../tests/subtrees.cpp) · [configuration-api](../tests/configuration.cpp) | [#1536](https://github.com/arcships/rutis/issues/1536) · 差异待决 |
| `loader/rows-gate-on-services` | 全部依赖就绪后才装载行 | [core](../tests/core.cpp) · [providers](../tests/providers.py) · [policy](../tests/policy.cpp) · [lifetime](../tests/lifetime.cpp) | [#1540](https://github.com/arcships/rutis/issues/1540) |
| `loader/services-by-name` | 按服务名替换提供者 | [providers](../tests/providers.py) · [wire-python](../tests/wire_values.py) · [wire-node](../tests/wire_values.py) · [wire-go](../tests/wire_values.py) | [#1540](https://github.com/arcships/rutis/issues/1540) |
| `loader/row-unload-leaves-nothing` | 行卸载释放全部资源 | [policy](../tests/policy.cpp) · [session-soak](../tests/session_soak.py) · [event-frames](../tests/event_frames.py) · [channels](../tests/channels.cpp) · [runtime-takeover](../tests/runtime_takeover.py) | [#1530](https://github.com/arcships/rutis/issues/1530) |
| `loader/reload-all-or-nothing` | 模块级重载与失败恢复 | [versions](../tests/versions.cpp) · [reload-py](../tests/reload.py) · [reload-node](../tests/reload.py) · [reload-bun](../tests/reload.py) · [reload-go](../tests/reload.py) | [#1537](https://github.com/arcships/rutis/issues/1537) · 差异待决 |
| `loader/instance-edits-all-or-none` | 全部实例修改全成或全退 | [instances](../tests/instances.cpp) · [configuration-api](../tests/configuration.cpp) · [subtrees](../tests/subtrees.cpp) | [#1538](https://github.com/arcships/rutis/issues/1538) |
| `loader/instance-close-leaves-nothing` | 关闭实例清空整棵子树 | [subtrees](../tests/subtrees.cpp) · [session-soak](../tests/session_soak.py) · [instances](../tests/instances.cpp) · [policy](../tests/policy.cpp) · [late-node](../tests/late_exports.py) · [late-cordis](../tests/late_exports.py) · [late-go](../tests/late_exports.py) · [late-bun](../tests/late_exports.py) | [#1538](https://github.com/arcships/rutis/issues/1538) |
| `loader/remote-runtime-lease` | 远程独占租约与接管 | [runtime-takeover](../tests/runtime_takeover.py) · [remote](../tests/remote.py) | [#1534](https://github.com/arcships/rutis/issues/1534) |
| `host/stop-on-signal` | 终止信号与正常退出 | [stop-signals](../tests/signals.py) · [framework](../tests/framework.py) | [#1539](https://github.com/arcships/rutis/issues/1539) |
| `host/killed-host-leaves-no-runtimes` | 强杀后子进程不残留 | [process-python](../tests/process_tree.py) · [process-node](../tests/process_tree.py) · [process-go](../tests/process_tree.py) · [framework](../tests/framework.py) | [#1539](https://github.com/arcships/rutis/issues/1539) |
| `host/dev-failed-reload-keeps-old` | 开发重载失败保留可用版本 | [versions](../tests/versions.cpp) · [reload-py](../tests/reload.py) · [reload-node](../tests/reload.py) · [reload-bun](../tests/reload.py) · [reload-go](../tests/reload.py) | [#1537](https://github.com/arcships/rutis/issues/1537) · 差异待决 |
| `host/reload-config` | 重读配置全成或全退 | [configuration](../tests/configuration.py) · [versions](../tests/versions.cpp) · [reload-py](../tests/reload.py) · [stop-signals](../tests/signals.py) | [#1537](https://github.com/arcships/rutis/issues/1537) |
| `sdk/managed-timers` | 托管定时器的取消与异步顺序 | [promises](../tests/promises.cpp) · [managed-py](../tests/managed.py) · [managed-node](../tests/managed.py) · [managed-bun](../tests/managed.py) | [#1541](https://github.com/arcships/rutis/issues/1541) |
