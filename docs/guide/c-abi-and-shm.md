# C ABI 与共享内存通道

[English](c-abi-and-shm.en.md)

本页说明统一 `rutis-ops` + `rutis-ffi` C ABI 与 Unix 共享内存通道的架构、所有权边界、线程与重入规则，以及实测微基准数据：

1. `rutis-ops` + `rutis-ffi`（头文件 `crates/rutis-ffi/include/rutis_ffi.h`，产物为 `cdylib`/`staticlib`/`rlib`，`RUTIS_ABI_VERSION = 1`，`RUTIS_OPS_VERSION = "1.0.0"`，共 33 个导出 C 函数与 22 个规范操作）：通过单一 `uint64_t` 句柄空间向 C、Kotlin、Python、Bun/Node、Go 与 Swift 提供三层接口——Schema 驱动 JSON 控制面、批处理二进制通道数据面，以及直连宿主 `EventBus` 与 `HostDispatch` 的进程内快速路径。
2. `rutis_bridge::pipe::shm`（仅 Unix，`#[cfg(unix)]`）：基于 `mmap(MAP_SHARED)` 双向 SPSC 环形缓冲区与 `UnixStream` 唤醒 socket 的无锁跨进程 `Channel` 实现，在 C ABI 侧通过 `channel.shmPair` / `channel.shmCreate` / `channel.shmAttach` 与 `rutis_channel_*` 使用。

---

## 1. 句柄空间、错误模型与代码生成

### 1.1 统一句柄生命周期

所有宿主实例（`Host`）、通道端点（`Channel`）和取消令牌（`Abort`）共用一个 `uint64_t` 句柄表；无需目标对象的全局操作传入 `RUTIS_GLOBAL_HANDLE`（`0ULL`）。在 JSON 请求与响应中，句柄以十进制字符串（例如 `"1"`）编码，避免 64 位整数在动态语言中丢失精度。

- `rutis_drop(handle)`（或控制面操作 `handle.drop`）：幂等释放任意类型句柄。
- `rutis_abort(abort_handle)`（或 `abort.cancel`）：立即触发由 `abort.create` 创建的取消令牌。
- `rutis_handle_finalizer()`：返回 `void (*)(void *)` 函数指针，可直接注册为 GC 语言（JVM/Kotlin、Python、V8）的原生终结器回调，传入 `(void *)(uintptr_t)handle` 自动调用 `rutis_drop`。

### 1.2 按调用分配的结构化 `RutisError`

`rutis-ffi` 不使用线程局部全局错误槽。所有可失败函数均接受 `RutisError **out_err` 参数（可传 `NULL`）：

- 每次调用入口若 `out_err != NULL`，会先将 `*out_err` 置为 `NULL`。
- 失败时分配独立的 `RutisError` 写入 `*out_err`，天然线程安全，支持多线程并发调用。
- 通过以下函数读取并释放：
  - `uint32_t rutis_error_code(const RutisError *err)`：读取稳定数字错误码（`err == NULL` 返回 `0`）。
  - `const char *rutis_error_message(const RutisError *err)`：借用可读错误文本（有效至 `rutis_error_free`）。
  - `const char *rutis_error_json(const RutisError *err)`：借用完整 JSON `ErrorEnvelope`（包含 `code`、`kind`、`message`、`retryable` 与可选 `details`）。
  - `void rutis_error_free(RutisError *err)`：释放错误对象（对 `NULL` 安全无操作）。

数字错误码分为 5 个域区间（对应头文件 `RUTIS_ERR_*` 宏）：

| 区间 | 宏与数值 | 含义 |
| --- | --- | --- |
| `1001–1005` | `INVALID_OP (1001)`、`INVALID_PARAMS (1002)`、`INVALID_HANDLE (1003)`、`MODE_MISMATCH (1004)`、`ABORTED (1005)` | 调度、参数校验、句柄查找、调用模式与取消错误 |
| `2001–2007` | `CONFIG_INVALID (2001)`、`HOST_START_FAILED (2002)`、`RECONCILE_FAILED (2003)`、`EDIT_FAILED (2004)`、`RELOAD_REFUSED (2005)`、`SHUTDOWN_TIMEOUT (2006)`、`HOST_CLOSED (2007)` | Host 与 Loader 生命周期错误 |
| `3001–3006` | `SERVICE_NOT_FOUND (3001)`、`NO_METHOD (3002)`、`BAD_ARGUMENT (3003)`、`REMOTE_THROWN (3004)`、`REENTRANT_CALL (3005)`、`BUFFER_TOO_SMALL (3006)` | 服务调用、事件派发与调用方缓冲区不足错误 |
| `4001–4005` | `CHANNEL_CLOSED (4001)`、`CHANNEL_REJECTED (4002)`、`HANDSHAKE_FAILED (4003)`、`SHM_FAILED (4004)`、`RECV_TIMEOUT (4005)` | 传输层、SHM 初始化与接收超时错误 |
| `5001–5002` | `INTERNAL_PANIC (5001)`、`INTERNAL_ERROR (5002)` | 跨 FFI 边界捕获的 panic 或内部错误 |

### 1.3 清单校验与 `rutis-xtask codegen`

`crates/rutis-ffi/include/rutis_ffi.h` 与 `crates/rutis-ops/manifest.json` 均由 `rutis-ops` 的 Rust 类型定义自动生成，包含 ABI 版本、22 个操作描述、JSON Schema 以及 SHA-256 摘要 `RUTIS_MANIFEST_DIGEST`：

```bash
# 重新生成 C 头文件、规范清单及绑定契约产物
cargo run -p rutis-xtask -- codegen

# CI 漂移检查（若生成产物与源码不一致则返回非零退出码）
cargo run -p rutis-xtask -- codegen --check
```

运行时可通过 `rutis_abi_version()`、`rutis_manifest_json()`（需调用 `rutis_free_string` 释放）以及 `rutis_call(0, "system.ping", "{}", &err)` 核对编译期与运行期的 ABI 版本和清单摘要。

---

## 2. 控制面（`rutis_call` 与流式订阅）

### 2.1 零 `Value` 树一元调用：`rutis_call`

```c
char *rutis_call(
    uint64_t handle,
    const char *op,
    const char *params_json,
    RutisError **out_err
);
```

- `rutis-ops` 分发器将 `&str` JSON 直接反序列化为强类型请求结构体，执行后直接将响应结构体序列化为 `String`，跳过中间 `serde_json::Value` 树分配。
- `params_json` 为 `NULL` 时等价于 `"{}"`。成功返回以 `\0` 结尾的 JSON 字符串，调用方必须调用一次 `rutis_free_string(ptr)` 释放；失败返回 `NULL` 并填充 `*out_err`。
- 在 `params_json` 顶层传入 `"__abort": "<abort_handle>"` 可为本次调用绑定取消令牌。

当前 22 个规范操作（均在 `rutis_ffi.h` 中导出 `RUTIS_OP_*` 宏）：

| 分组 | 操作名 | 目标句柄 | 模式 | 说明 |
| --- | --- | --- | --- | --- |
| 系统与生命周期 | `system.ping`、`abort.create`、`handle.drop` | `0`（全局） | `call` | 返回版本/摘要、创建取消令牌、释放句柄 |
| 取消 | `abort.cancel` | `Abort` | `call` | 触发取消令牌 |
| 通道管理 | `channel.memoryPair`、`channel.shmPair`、`channel.shmCreate`、`channel.shmAttach` | `0`（全局） | `call` | 创建进程内内存对、SHM 对或跨进程 SHM 端点 |
| 通道关闭 | `channel.close` | `Channel` | `call` | 以 `done` / `replaced` / `rejected` 关闭端点 |
| Host 启动 | `host.start` | `0`（全局） | `call` | 启动嵌入式 `Host` 及可选进程内运行时通道 |
| Host 控制与观测 | `host.waitReady`、`host.reconcile`、`host.edit`、`host.reload`、`host.status`、`host.entries`、`host.diagnostics`、`host.check`、`host.openChannel`、`host.call`、`host.shutdown` | `Host` | `call` | 就绪等待、行配置协调/编辑/重载、状态诊断、干跑校验、开启会话通道、统一服务 RPC、优雅停机 |
| Host 事件流 | `host.watch` | `Host` | `stream` | 订阅 Loader、服务、Fiber 与内核错误事件 |

### 2.2 服务端流：`rutis_stream_open` / `rutis_stream_next` 与 `rutis_stream`

流式操作（`OpMode::Stream`，如 `host.watch`）输出连续 JSON `StreamFrame`：事件帧为 `{"type":"event","seq":N,"data":...}`，且每条流最终精确产出一条终止帧 `{"type":"end","seq":N,"outcome":"completed"|"cancelled"|"errored","error":...}`。提供拉取与推送两种消费方式：

- **拉取模式**（适合协程、事件循环与 GC 语言，避免在 FFI 回调内跨线程回调脚本引擎）：
  1. `RutisStream *st = rutis_stream_open(host, RUTIS_OP_HOST_WATCH, params_json, &err)`。
  2. 循环调用 `char *frame = rutis_stream_next(st, timeout_ms, &err)`（`timeout_ms == UINT64_MAX` 无限等待）：
     - 返回非 `NULL`：有效 JSON 帧，消费后调用 `rutis_free_string(frame)`。
     - 返回 `NULL` 且 `err == NULL`：流已正常结束。
     - 返回 `NULL` 且 `err != NULL`：出错或超时（`RUTIS_ERR_RECV_TIMEOUT`）。
  3. 结束时调用 `rutis_stream_free(st)`。
- **推送模式**：`rutis_stream(host, op, params_json, cb, userdata, &err)` 在当前调用线程阻塞运行至流结束，对每一帧同步调用 `cb(frame_json, userdata)`（`frame_json` 仅在回调期间有效）。可在另一线程通过 `rutis_abort(abort_handle)` 取消（配合 `params_json` 中的 `"__abort"`）。

---

## 3. 批处理二进制通道数据面（`rutis_channel_*`）

任意 `Channel` 句柄（来自 `channel.memoryPair`、`channel.shmPair`、`channel.shmCreate`、`channel.shmAttach`、`host.openChannel` 或 `host.start` 返回的 `localChannel`）均使用同一组零 JSON 二进制收发函数。底层 `ManagedChannel` 为发送端与接收端分别持有独立互斥锁，支持全双工并发读写无锁竞争。

状态码约定：`0` 表示成功，`1` 表示对端正常关闭（EOF），`-1` 表示错误或超时（详情写入 `*out_err`）。`timeout_ms == UINT64_MAX` 表示无限阻塞。

| 函数 | 语义与内存行为 |
| --- | --- |
| `rutis_channel_send(ch, ptr, len, out_err)` | 发送单帧二进制数据 |
| `rutis_channel_send_batch(ch, packed_ptr, packed_len, out_count, out_err)` | 单次 FFI 调用发送按 `[u32_le len][bytes]...` 打包的多帧；若 `out_count != NULL` 写入已发送帧数 |
| `rutis_channel_recv(ch, timeout_ms, out_frame, out_err)` | 阻塞接收单帧并写入 `*out_frame`（`RutisBytes`），调用方须用 `rutis_bytes_free` 释放 |
| `rutis_channel_recv_into(ch, timeout_ms, out_buf, out_cap, out_len, out_err)` | 零分配直接拷贝到调用方缓冲区 `out_buf[..out_cap]`；若 `out_cap` 不足，帧保留在通道内不丢失，将所需字节数写入 `*out_len`，返回 `-1` 与 `RUTIS_ERR_BUFFER_TOO_SMALL (3006)`，扩容后可直接重试 |
| `rutis_channel_recv_batch(ch, timeout_ms, max_frames, max_bytes, out_packed, out_err)` | 阻塞至多 `timeout_ms` 等待首帧，随后立即非阻塞排干队列中就绪帧（不超过 `max_frames` 与 `max_bytes`），按 `[u32_le len][bytes]...` 写入 `*out_packed`（须用 `rutis_bytes_free` 释放） |
| `rutis_channel_try_recv_batch(ch, max_frames, max_bytes, out_packed, out_err)` | 非阻塞批量排干：队列为空且通道未关闭时返回 `0` 且 `out_packed->len == 0`，正常 EOF 返回 `1` |

关闭通道调用 `rutis_call(ch, RUTIS_OP_CHANNEL_CLOSE, "{\"kind\":\"done\"}", &err)`，释放句柄调用 `rutis_drop(ch)`。

---

## 4. 进程内 `EventBus` 与 `HostDispatch` 快速路径（`rutis_fast_*`）

`rutis_fast_*` 不维护独立的 FFI 旁路注册表，而是直接绑定到 `Host` 句柄对应的内核 `Ctx`：

### 4.1 同步事件与 `EventBus`

- `uint64_t rutis_fast_on_sync(host, event, cb, userdata, out_err)`：在 `host` 的 `EventBus` 上注册同步监听器，成功返回 `listener_id >= 1`，失败返回 `0`。
- `int32_t rutis_fast_off(host, listener_id, out_err)`：在当前线程立即从 `EventBus` 摘除监听器（后续派发不再命中），支持在回调内部重入自注销。
- `int32_t rutis_fast_bail_into(host, event, payload, payload_len, out_buf, out_cap, out_len, out_err)`：同步执行 `bail` 派发并将首个非空字节结果直接拷入调用方缓冲区；返回 `0` 表示有结果、`1` 表示无结果、`-1` 表示出错（缓冲区不足时写入所需长度到 `*out_len` 并返回 `RUTIS_ERR_BUFFER_TOO_SMALL`）。
- `int32_t rutis_fast_emit(host, event, payload, payload_len, out_err)`：按事件名 FIFO 入队并异步派发，可在回调内部重入调用。

### 4.2 统一服务注册（`host_key(name)` 与 `as_any()` 下转）

- `rutis_fast_service_register(host, service, cb, userdata, out_err)` / `rutis_fast_service_register_methods(host, service, methods_json, cb, userdata, out_err)`：构造实现 `HostDispatch` 的 `FastHostService`，并直接注册到宿主内核 `Ctx::provide_at(host_key(service), ...)`；传入方法名数组（如 `["now"]`）后，跨语言运行时（Bun/Python/Node/Go/Swift）插件与远端 `Session` 对端均可直接注入并调用该服务。
- `rutis_fast_service_call_into(host, service, method, payload, payload_len, out_buf, out_cap, out_len, out_err)`：按 `host_key(service)` 查找服务后，通过 `HostDispatch::as_any().downcast_ref::<FastHostService>()` 命中进程内二进制直调路径，绕过 JSON 序列化与异步调度，直接将结果拷入 `out_buf`；若目标为普通 Rust/插件/远端服务，则自动回退到标准 `call_service` 路径（按 JSON 参数数组解析 `payload`）。
- `rutis_fast_service_unregister(host, service, out_err)`：从内核 `Ctx` 注销该快速服务。

### 4.3 `RutisBytes` 所有权、回调线程与重入规则

`RutisBytes` 定义为 `{ uint8_t *ptr; size_t len; size_t cap; }`：

- **Rust 返回给调用方**：`rutis_channel_recv`、`rutis_channel_recv_batch`、`rutis_channel_try_recv_batch` 返回状态 `0` 且 `len > 0` 时写入 Rust 分配的缓冲区，调用方必须且仅能调用一次 `rutis_bytes_free(buf)` 或指针版 `rutis_bytes_free_ptr(&buf)`（释放后自动归零，幂等且避免 24 字节按值结构体传递）释放。
- **回调返回给 Rust**：在 `RutisFastEventCb` 或 `RutisFastServiceCb` 内返回字节结果时，必须调用 `rutis_bytes_alloc(len)` 或指针版 `rutis_bytes_alloc_into(len, out_result)` 分配缓冲区、写入数据、赋值给 `*out_result` 并返回 `RUTIS_FAST_OK (0)`。回调返回后所有权移交 `rutis-ffi`，回调不得再释放。若返回 `RUTIS_FAST_NO_RESULT (1)` 或负值错误码，请勿写入 `*out_result`（即使误写，`rutis-ffi` 也会释放以防泄漏）。
- **借用输入**：传给回调的 `payload`、`method`、`frame_json` 指针仅在回调执行期间有效；`userdata` 须在监听器或服务注销前保持有效。
- **运行时线程与重入**：`rutis-ffi` 内部共享一个多线程 Tokio 运行时。`rutis_fast_bail_into` 与命中 `FastHostService` 的 `rutis_fast_service_call_into` 均在调用方线程上同步执行回调；`rutis_fast_off` 在回调中重入安全（若清理 Future 处于 `Poll::Pending`，交由后台运行时完成）；`rutis_call`、`rutis_stream_next` 与 `rutis_stream` 会检测当前线程是否已处于 Tokio 上下文，避免嵌套 `block_on` panic；所有导出函数均捕获 panic 并转换为 `RUTIS_ERR_INTERNAL_PANIC (5001)`。
- **Host 句柄生命周期（`host.shutdown` 与 `rutis_drop`）**：常规退场建议先调用 `host.shutdown`（可自定义 `deadlineMs`、选择是否 `killProcesses`，并检查返回的 `clean` / `stillRunning`），再调用 `rutis_drop(host)` 释放句柄。若调用方或语言侧 GC/finalizer 未调用 `host.shutdown` 即直接执行 `rutis_drop(host)`（或 Rust 侧直接释放最后的 `ManagedHost`），`rutis_drop` / `ManagedHost::drop` 会自动同步关停该宿主（5 秒清理超时 + `own_processes_exit` + 超时则仅终止该宿主自身的子进程 `kill_own_processes`），确保不会遗留孤儿运行时进程，也不影响同进程内其他宿主实例。

---

## 5. Unix 共享内存环形通道（`rutis_bridge::pipe::shm`）

仅在 Unix（Linux / macOS）可用；在 Windows 上调用 SHM 操作将返回 `RUTIS_ERR_SHM_FAILED (4004)`。

### 5.1 内存布局与传输特性

- 使用已解除链接的匿名共享内存文件（`mmap(MAP_SHARED)`）：包含 4 KiB 头部与两个独立 64 字节缓存行对齐的 SPSC 环形缓冲区（双向各一条），默认单方向容量 `DEFAULT_RING_CAP = 8 MiB`（须为 `>= 4096` 的 2 的幂）。
- 单帧最大负载为 `ring_cap - 4` 字节（每帧前附 4 字节小端长度头）。
- 活跃收发期间自旋 `SPIN_ITERS = 2000` 次零系统调用完成入队/出队；空闲时退避到两条单向 `UnixStream` 唤醒 socket 休眠并即时检测对端退出。
- `send_batch` 将一批帧连续写入环形缓冲区后仅执行一次原子 `write_pos` 发布与一次唤醒检查。

### 5.2 Rust API（`rutis_bridge::pipe::shm`）

- `pair()` / `pair_with_capacity(ring_cap)`：返回同进程或 `fork` 共享的 `(Channel, Channel)`。
- `create_cross_process(ring_cap)`：返回 `(host_channel, peer_shm_fd, peer_send_wake, peer_recv_wake)`。
- `attach_peer(shm_fd, send_wake, recv_wake)`：Rust 底层接口中 `shm_fd` 仅在 `mmap` 期间借用（调用方需自行关闭），`(send_wake, recv_wake)` 所有权移交通道。

### 5.3 跨进程 C ABI 流程与文件描述符所有权

通过控制面 `channel.shmCreate` / `channel.shmAttach` 建立跨进程 SHM 通道：

1. 宿主调用 `rutis_call(0, RUTIS_OP_CHANNEL_SHM_CREATE, "{\"ringCapacity\":8388608}", &err)`（传 `"{}"` 使用默认 8 MiB），返回 JSON `{"hostChannel":"...","shmFd":N,"peerSendWakeFd":M,"peerRecvWakeFd":K}`。
2. 宿主将三个对端文件描述符通过继承或 `SCM_RIGHTS` 传递给子进程，随后在宿主侧关闭属于子进程的这三个 fd。
3. 子进程调用 `rutis_call(0, RUTIS_OP_CHANNEL_SHM_ATTACH, "{\"shmFd\":N,\"sendWakeFd\":M,\"recvWakeFd\":K}", &err)`，返回 `{"channel":"..."}`：
   - **三个描述符的所有权全部移交 `channel.shmAttach`**：`shmFd` 在内部 `mmap` 完成后自动关闭，`sendWakeFd` 与 `recvWakeFd` 由通道对象持有并在通道释放时关闭。调用 `channel.shmAttach` 后，子进程不得再次 `close` 这三个 fd。
4. 两端使用 `rutis_channel_send*` / `rutis_channel_recv*` 收发二进制帧，结束时调用 `channel.close` 与 `rutis_drop`。

---

## 6. 实测微基准数据

复现命令：

```bash
cargo run --release -p rutis-ffi --example ffi_bench
```

基准源码位于 `crates/rutis-ffi/examples/ffi_bench.rs`。以下结果在 **Apple M4（macOS `Darwin arm64`，`rustc 1.100.1`，`--release`）** 上实测获得，每项预热后取 5 轮计时中位数（配合 `std::hint::black_box`，SHM 环形容量 `262144` 字节）：

| 基准项 | 中位延迟 | 延迟（µs） | 吞吐量 |
| --- | ---: | ---: | ---: |
| `rutis_call(0, "system.ping", "{}")`（零 `Value` 树控制面往返） | `319.9 ns/op` | `0.320 µs/op` | `3,126,417 ops/s` |
| `channel.memoryPair` `send` + `recv_into`（64 B，调用方栈缓冲） | `93.1 ns/op` | `0.093 µs/op` | `10,744,215 ops/s` |
| `channel.memoryPair` `send` + `recv_into`（4 KiB，调用方栈缓冲） | `176.7 ns/op` | `0.177 µs/op` | `5,659,630 ops/s` |
| `channel.shmPair` `send` + `recv_into`（64 B，调用方栈缓冲） | `86.2 ns/op` | `0.086 µs/op` | `11,605,192 ops/s` |
| `channel.shmPair` `send` + `recv_into`（4 KiB，调用方栈缓冲） | `192.8 ns/op` | `0.193 µs/op` | `5,186,027 ops/s` |
| `channel.shmPair` `send_batch` + `recv_batch`（64 × 64 B，均摊单帧） | `36.6 ns/frame` | `0.037 µs/frame` | `27,336,798 frames/s` |
| `rutis_fast_bail_into`（`EventBus` 同步监听器，64 B） | `246.9 ns/op` | `0.247 µs/op` | `4,049,505 ops/s` |
| `rutis_fast_service_call_into`（`FastHostService` 直调，64 B） | `105.4 ns/op` | `0.105 µs/op` | `9,485,191 ops/s` |
| `rutis_call(host, "host.call", ...)`（同一 64 B `FastHostService` 的 JSON RPC） | `745.7 ns/op` | `0.746 µs/op` | `1,340,956 ops/s` |

关键对比：

- **批处理摊销**：`shmPair` 单批 64 × 64 B 耗时 `2341.2 ns/batch`（`2.341 µs/batch`），均摊每帧 `36.6 ns`，较单帧 `shmPair` 64 B（`86.2 ns/op`）单帧吞吐提升 **2.36×**。
- **快速服务直调 vs JSON 控制面 RPC**：调用同一注册在 `host_key("bench")` 的 `FastHostService`（相同 64 B 负载），`rutis_fast_service_call_into`（`105.4 ns/op`）比 `rutis_call(host, "host.call", ...)`（`745.7 ns/op`）快 **7.07×**。
