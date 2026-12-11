# C ABI 与共享内存通道

[English](c-abi-and-shm.en.md)

本页说明两项附加传输与互操作 API 的用法、所有权边界、回调线程与重入规则：

1. `rutis-ffi`（头文件 `crates/rutis-ffi/include/rutis_ffi.h`，产物为 `cdylib`/`rlib`）：进程内稳定 C ABI，供 C、Python（`ctypes`/`cffi`）、Bun（`bun:ffi`）、Node、Go（`cgo`）与 Swift 直接调用 `rutis::EventBus`、进程内二进制服务和 Unix 共享内存通道。
2. `rutis_bridge::pipe::shm`（仅 Unix，`#[cfg(unix)]`）：基于 `mmap(MAP_SHARED)` 双向 SPSC 环形缓冲区与 `UnixStream` 唤醒 socket 的跨进程 `Channel` 实现。

---

## 1. `rutis-ffi` 进程内 C ABI

### 1.1 状态码与错误读取

| 常量 | 值 | 含义 |
| --- | --- | --- |
| `RUTIS_OK` | `0` | 成功，且产生了结果（若有输出参数） |
| `RUTIS_NO_RESULT` | `1` | 成功但无结果（或 `rutis_shm_recv` 遇到对端正常 EOF） |
| `RUTIS_ERR_NULL` | `-1` | 传入了空指针 |
| `RUTIS_ERR_UTF8` | `-2` | 名称或方法名不是合法 UTF-8 |
| `RUTIS_ERR_RUNTIME` | `-3` | 内核执行错误、系统调用错误或内部错误 |
| `RUTIS_ERR_CLOSED` | `-4` | 运行时正在关闭（已请求 `rutis_runtime_free`）或 SHM 通道已关闭 |
| `RUTIS_ERR_INVALID` | `-5` | 无效参数（如未知 `listener_id`、未注册服务名、非法 `ring_cap`） |
| `RUTIS_ERR_BUFFER_TOO_SMALL` | `-6` | `rutis_bail_raw_into` 的调用方缓冲区不足，`*out_len` 已写入所需字节数 |
| `RUTIS_ERR_REENTRANT` | `-7` | 回调重入 `rutis_serial_raw`/`rutis_parallel_raw` 时遇到需要挂起等待的异步监听器 |

失败后可在**同一线程**立即调用 `const char *rutis_last_error(void)` 读取以 `\0` 结尾的错误文本（返回指针有效至该线程下一次 `rutis-ffi` 调用）。

### 1.2 生命周期与事件/服务调用

1. 调用 `RutisRuntime *rt = rutis_runtime_new()` 创建实例；不再使用时调用 `rutis_runtime_free(rt)` 释放全部已注册监听器并销毁运行时。
2. 通过 `rutis_on_sync(rt, name, name_len, cb, user_data)` 注册同步监听器，返回非零 `listener_id`（失败返回 `0`）；通过 `rutis_off(rt, listener_id)` 注销。
3. 所有事件派发都经过 `rutis::EventBus`：
   - `rutis_bail_raw` / `rutis_bail_raw_into`：`bail` 模式（同步首个非空结果返回）；`rutis_bail_raw_into` 将结果直接写入调用方缓冲区，避免为返回值分配 `RutisBuf`。
   - `rutis_serial_raw`：`serial` 模式。
   - `rutis_parallel_raw`：`parallel` 模式。
   - `rutis_emit_raw`：`emit` 模式（按事件名严格 FIFO）。
4. 进程内二进制服务使用 `rutis_service_register_raw`、`rutis_service_call_raw`、`rutis_service_unregister`。

### 1.3 Buffer 所有权规则

`RutisBuf` 定义为 `{ uint8_t *ptr; size_t len; size_t cap; }`：

- **Rust 返回给调用方**：`rutis_bail_raw`、`rutis_serial_raw`、`rutis_service_call_raw`、`rutis_shm_recv` 在返回 `RUTIS_OK` 且 `out_result != NULL` 时，会把 Rust 分配的缓冲区写入 `*out_result`。调用方必须且只能调用一次 `rutis_buf_free(buf)` 释放；若返回 `RUTIS_NO_RESULT` 或错误码，则 `*out_result` 置空（`ptr == NULL`），不需要释放（对空 `RutisBuf` 调用 `rutis_buf_free` 是安全的空操作）。
- **回调返回给 Rust**：在 `RutisEventCb` 或 `RutisServiceCb` 内，若要返回字节结果，必须通过 `rutis_buf_alloc(len)` 分配 `RutisBuf`、拷贝数据后写入 `*out_result` 并返回 `RUTIS_OK`。回调返回后所有权移交 `rutis-ffi`，回调方**不得**再释放该 `RutisBuf`。若回调返回 `RUTIS_NO_RESULT` 或负错误码，请勿写入 `*out_result`（即使误写，`rutis-ffi` 也会释放以避免泄漏）。
- **输入指针借用**：传入回调的 `payload` / `method` / `args` 仅在回调执行期间有效；`user_data` 必须在其注册的监听器或服务尚未注销期间保持有效。

### 1.4 回调线程

`RutisRuntime` 内部持有单线程（`current_thread`）Tokio runtime。所有通过 `rutis_on_sync` 与 `rutis_service_register_raw` 注册的外部回调均在**发起该次派发/调用的线程上同步执行**，不会跨线程转移到未知工作线程，可直接对接 Python GIL、Bun `JSCallback` 或其他线程亲和的外部运行时。

### 1.5 重入规则

从 `RutisEventCb` 或 `RutisServiceCb` 内部重入同一 `rt` 不会触发 Tokio 嵌套 `block_on` panic 或进程中止，各接口语义如下：

- `rutis_bail_raw` / `rutis_bail_raw_into` / `rutis_on_sync` / `rutis_service_*`：直接同步执行。
- `rutis_serial_raw` / `rutis_parallel_raw`：在已处于 Tokio 上下文时改为就地轮询（inline poll）。当匹配监听器均为同步 FFI 监听器（`rutis_on_sync`）时立即完成并返回正常结果；若同一总线上存在真正挂起（`Poll::Pending`）的 Rust 异步监听器，则返回 `RUTIS_ERR_REENTRANT`（`-7`）而不是阻塞或 panic。
- `rutis_emit_raw`：同步校验并压入事件名对应的 FIFO 队列，不嵌套 `block_on`（向同名事件重入 emit 也不会自死锁），并在最外层 FFI 调用返回前排干执行。
- `rutis_off`：在当前线程立即将监听器从事件表摘除（后续派发不再命中），其余异步清理就地完成或在最外层 FFI 调用返回前排干。
- `rutis_runtime_free`：若在活跃回调栈内调用，不会立即释放 `rt`（避免悬垂指针与嵌套 `block_on`），而是标记延迟释放并设置 `rutis_last_error()`；该 `rt` 之后的重入调用将返回 `RUTIS_ERR_CLOSED`，待最外层 FFI 调用退出时由外层自动完成监听器销毁与内存释放。调用方在最外层返回后不得再使用 `rt`。

---

## 2. Unix 共享内存环形通道（`rutis_bridge::pipe::shm` 与 `rutis_shm_*`）

仅在 Unix（Linux / macOS）可用，Windows 上不包含该模块。

### 2.1 架构与消息上限

- 使用匿名已解除链接的共享内存文件（`mmap(MAP_SHARED)`），包含 4 KiB 头部与两个独立缓存行对齐的 SPSC 环形缓冲区（宿主→对端、对端→宿主），每方向默认容量 `DEFAULT_RING_CAP = 8 MiB`（须为 `>= 4096` 的 2 的幂）。
- 单条帧最大字节数为 `ring_cap - 4`（帧头为 4 字节小端长度）。
- 活跃收发期间自旋 `SPIN_ITERS` 次无系统调用完成零拷贝入队/出队；空闲时通过两条单向 `UnixStream` 唤醒 socket 休眠/唤醒，并即时感知对端退出。

### 2.2 Rust API（`rutis_bridge::pipe::shm`）

- `pair()` / `pair_with_capacity(ring_cap)`：返回同进程或 `fork` 共享的 `(Channel, Channel)`。
- `create_cross_process(ring_cap)`：返回 `(host_channel, peer_shm_fd, peer_send_wake, peer_recv_wake)`。宿主将三个 fd 传递给子进程（经继承或 `SCM_RIGHTS`）。
- `attach_peer(shm_fd, send_wake, recv_wake)`：子进程根据传入的 `shm_fd` 与两条唤醒 `UnixStream` 建立对端 `Channel`。

### 2.3 C ABI 与文件描述符所有权（`rutis_shm_*`）

- 同进程成对创建：`rutis_shm_pair(&a, &b)`。
- 跨进程创建与挂载：
  1. 宿主调用 `rutis_shm_create(ring_cap, &host, &peer_shm_fd, &peer_send_wake_fd, &peer_recv_wake_fd)`（`ring_cap == 0` 表示默认 8 MiB）。
  2. 宿主将三个 fd 交给子进程后，在宿主进程关闭属于子进程侧的三个 fd（或直接在同进程测试中传给 `rutis_shm_attach`）。
  3. 对端调用 `RutisShmChannel *peer = rutis_shm_attach(peer_shm_fd, peer_send_wake_fd, peer_recv_wake_fd)`：
     - **`peer_send_wake_fd` 与 `peer_recv_wake_fd`**：所有权在调用 `rutis_shm_attach` 时转移给通道（无论挂载成功或失败都由通道负责关闭，调用方不得再次 `close`）。
     - **`peer_shm_fd`**：仅在 `rutis_shm_attach` 执行 `mmap` 期间借用；`rutis_shm_attach` 返回后映射保持有效，调用方应自行 `close(peer_shm_fd)` 避免 fd 泄漏。
- 收发与关闭：
  - `rutis_shm_send(ch, data, len)`：发送单帧；通道关闭返回 `RUTIS_ERR_CLOSED`。
  - `rutis_shm_recv(ch, &out_msg)`：阻塞接收下一帧，成功返回 `RUTIS_OK`（需用 `rutis_buf_free(out_msg)` 释放），正常 EOF 返回 `RUTIS_NO_RESULT`，异常关闭返回 `RUTIS_ERR_CLOSED`。
  - `rutis_shm_close(ch)`：半关闭并唤醒阻塞中的收发端（可跨线程调用）。
  - `rutis_shm_free(ch)`：关闭并释放通道对象（确保无其他线程并发访问 `ch` 后调用）。
