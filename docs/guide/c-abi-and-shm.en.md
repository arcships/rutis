# C ABI and Shared-Memory Channel

[中文](c-abi-and-shm.md)

This page documents usage, ownership, callback-thread guarantees, and reentrancy rules for two additive FFI and transport interfaces:

1. `rutis-ffi` (header `crates/rutis-ffi/include/rutis_ffi.h`, built as `cdylib`/`rlib`): a stable in-process C ABI for C, Python (`ctypes`/`cffi`), Bun (`bun:ffi`), Node, Go (`cgo`), and Swift calling `rutis::EventBus`, in-process binary services, and Unix shared-memory channels.
2. `rutis_bridge::pipe::shm` (Unix only, `#[cfg(unix)]`): a lock-free cross-process `Channel` backed by `mmap(MAP_SHARED)` SPSC ring buffers and `UnixStream` wakeup sockets.

---

## 1. `rutis-ffi` In-Process C ABI

### 1.1 Status Codes and Error Retrieval

| Constant | Value | Meaning |
| --- | --- | --- |
| `RUTIS_OK` | `0` | Success (with result written to output parameter when applicable) |
| `RUTIS_NO_RESULT` | `1` | Success with no result (or clean peer EOF on `rutis_shm_recv`) |
| `RUTIS_ERR_NULL` | `-1` | Null pointer argument |
| `RUTIS_ERR_UTF8` | `-2` | Event name or service/method name is not valid UTF-8 |
| `RUTIS_ERR_RUNTIME` | `-3` | Kernel execution error, OS/syscall failure, or internal error |
| `RUTIS_ERR_CLOSED` | `-4` | Runtime is closing (`rutis_runtime_free` requested) or SHM channel closed |
| `RUTIS_ERR_INVALID` | `-5` | Invalid argument (unknown `listener_id`, unregistered service, invalid `ring_cap`) |
| `RUTIS_ERR_BUFFER_TOO_SMALL` | `-6` | Caller buffer passed to `rutis_bail_raw_into` is too small; `*out_len` holds required bytes |
| `RUTIS_ERR_REENTRANT` | `-7` | Reentrant `rutis_serial_raw`/`rutis_parallel_raw` encountered an async listener that suspended (`Poll::Pending`) |

After any negative return code, call `const char *rutis_last_error(void)` on the **same thread** to read a NUL-terminated error string (valid until the next `rutis-ffi` call on that thread).

### 1.2 Lifecycle, Events, and Services

1. Create a runtime with `RutisRuntime *rt = rutis_runtime_new()`, and release it with `rutis_runtime_free(rt)`.
2. Register synchronous listeners with `rutis_on_sync(rt, name, name_len, cb, user_data)` (returns a non-zero `listener_id`, or `0` on error) and unregister with `rutis_off(rt, listener_id)`.
3. All event calls route through `rutis::EventBus`:
   - `rutis_bail_raw` / `rutis_bail_raw_into`: synchronous `bail` dispatch; `rutis_bail_raw_into` copies directly into caller-owned memory without allocating a `RutisBuf`.
   - `rutis_serial_raw`: `serial` dispatch.
   - `rutis_parallel_raw`: `parallel` dispatch.
   - `rutis_emit_raw`: per-name FIFO `emit` dispatch.
4. Register, invoke, and remove direct in-process binary services with `rutis_service_register_raw`, `rutis_service_call_raw`, and `rutis_service_unregister`.

### 1.3 Buffer Ownership

`RutisBuf` is `{ uint8_t *ptr; size_t len; size_t cap; }`:

- **Returned from Rust to caller**: `rutis_bail_raw`, `rutis_serial_raw`, `rutis_service_call_raw`, and `rutis_shm_recv` write a Rust-allocated buffer to `*out_result` when returning `RUTIS_OK` (and `out_result != NULL`). The caller must free it exactly once with `rutis_buf_free(buf)`. On `RUTIS_NO_RESULT` or error, `*out_result` is cleared (`ptr == NULL`); calling `rutis_buf_free` on an empty `RutisBuf` is a safe no-op.
- **Returned from callback to Rust**: inside `RutisEventCb` or `RutisServiceCb`, allocate any return payload with `rutis_buf_alloc(len)`, copy bytes into `buf.ptr`, assign `*out_result = buf`, and return `RUTIS_OK`. Ownership transfers to `rutis-ffi` upon callback return; the callback must not free that `RutisBuf`. When returning `RUTIS_NO_RESULT` or a negative error code, leave `*out_result` empty (any buffer written is freed by `rutis-ffi` to avoid leaks).
- **Borrowed inputs**: `payload`, `method`, and `args` pointers passed into a callback are borrowed only for the duration of that callback. `user_data` must stay valid until the listener or service is unregistered.

### 1.4 Callback Thread

`RutisRuntime` owns a `current_thread` Tokio runtime. Every `RutisEventCb` and `RutisServiceCb` runs **synchronously on the thread that invoked the dispatch or service call**, never on an arbitrary background worker thread. Foreign runtimes with thread affinity (Python GIL, Bun `JSCallback`, UI threads) can be called directly.

### 1.5 Reentrancy Rules

Calling back into the same `RutisRuntime` from inside `RutisEventCb` or `RutisServiceCb` never nests `Runtime::block_on` and never panics/aborts across `extern "C"`:

- `rutis_bail_raw`, `rutis_bail_raw_into`, `rutis_on_sync`, `rutis_service_*`: execute synchronously inline.
- `rutis_serial_raw`, `rutis_parallel_raw`: when already inside a Tokio runtime context, poll inline without calling `block_on`. Synchronous FFI listeners (`rutis_on_sync`) complete immediately with their normal result; if an async Rust listener on the same bus suspends (`Poll::Pending`), the call returns `RUTIS_ERR_REENTRANT` (`-7`).
- `rutis_emit_raw`: validates and enqueues synchronously onto the per-name FIFO queue without nesting `block_on` (re-emitting the same event name never deadlocks), and drains before the outermost FFI call returns.
- `rutis_off`: withdraws the listener from the event bus immediately on the calling thread so later dispatches never invoke it, and completes or queues remaining async cleanup to drain before the outermost FFI call returns.
- `rutis_runtime_free`: if invoked while an FFI dispatch/callback is active on `rt`, deallocation is deferred instead of freeing `rt` in place (avoiding UAF and nested `block_on`). Subsequent calls on `rt` return `RUTIS_ERR_CLOSED`, and the outermost FFI call frees `rt` as it exits. The caller must not use `rt` after the outermost call returns.

---

## 2. Unix Shared-Memory Ring Channel (`rutis_bridge::pipe::shm` and `rutis_shm_*`)

Available on Unix targets (Linux and macOS) only.

### 2.1 Layout and Limits

- Backed by an unlinked anonymous file mapped with `mmap(MAP_SHARED)`: a 4 KiB header followed by two cache-line-isolated SPSC ring buffers (host→peer and peer→host), defaulting to `DEFAULT_RING_CAP = 8 MiB` per direction (must be a power of two `>= 4096`).
- Maximum framed message size is `ring_cap - 4` bytes (4-byte little-endian length prefix).
- Spins for `SPIN_ITERS` iterations on active traffic with zero syscalls, falling back to two unidirectional `UnixStream` wakeup sockets when idle and to detect peer exit.

### 2.2 Rust API (`rutis_bridge::pipe::shm`)

- `pair()` / `pair_with_capacity(ring_cap)`: returns a connected `(Channel, Channel)` pair for in-process or post-`fork` use.
- `create_cross_process(ring_cap)`: returns `(host_channel, peer_shm_fd, peer_send_wake, peer_recv_wake)` for passing peer file descriptors to a child process via inheritance or `SCM_RIGHTS`.
- `attach_peer(shm_fd, send_wake, recv_wake)`: maps the peer side from `shm_fd` (borrowed during `mmap`) and takes ownership of `(send_wake, recv_wake)`.

### 2.3 C ABI and File-Descriptor Ownership (`rutis_shm_*`)

- In-process pair: `rutis_shm_pair(&a, &b)`.
- Cross-process create and attach:
  1. Host calls `rutis_shm_create(ring_cap, &host, &peer_shm_fd, &peer_send_wake_fd, &peer_recv_wake_fd)` (`ring_cap == 0` selects the 8 MiB default).
  2. Host transfers the three peer fds to the child process (and closes its own copies of the peer fds once handed off).
  3. Peer calls `RutisShmChannel *peer = rutis_shm_attach(peer_shm_fd, peer_send_wake_fd, peer_recv_wake_fd)`:
     - **`peer_send_wake_fd` and `peer_recv_wake_fd`**: ownership transfers into `rutis_shm_attach` (closed automatically on attach failure or when `rutis_shm_free` runs; caller must not close them again).
     - **`peer_shm_fd`**: borrowed only while `mmap` runs inside `rutis_shm_attach`; the mapping stays valid afterwards, so the caller should `close(peer_shm_fd)` once `rutis_shm_attach` returns.
- Send, receive, and shutdown:
  - `rutis_shm_send(ch, data, len)`: sends one framed message (`RUTIS_ERR_CLOSED` after close).
  - `rutis_shm_recv(ch, &out_msg)`: blocks for the next frame; returns `RUTIS_OK` (caller frees `out_msg` with `rutis_buf_free`), `RUTIS_NO_RESULT` on clean EOF, or `RUTIS_ERR_CLOSED` on error/rejection.
  - `rutis_shm_close(ch)`: marks closed and wakes blocked readers/writers (safe to call from another thread).
  - `rutis_shm_free(ch)`: closes and frees `ch` once no other thread accesses it.
