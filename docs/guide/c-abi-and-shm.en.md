# C ABI and Shared-Memory Channel

[中文](c-abi-and-shm.md)

This page documents the unified `rutis-ops` + `rutis-ffi` C ABI and Unix shared-memory channel architecture, ownership boundaries, threading and reentrancy rules, and measured micro-benchmarks:

1. `rutis-ops` + `rutis-ffi` (header `crates/rutis-ffi/include/rutis_ffi.h`, built as `cdylib`/`staticlib`/`rlib`, `RUTIS_ABI_VERSION = 1`, `RUTIS_OPS_VERSION = "1.0.0"`, 33 exported C functions and 22 canonical operations): one unified `uint64_t` handle space for C, Kotlin, Python, Bun/Node, Go, and Swift covering a schema-driven JSON control plane, a batched binary channel data plane, and in-process `EventBus` / `HostDispatch` fast paths.
2. `rutis_bridge::pipe::shm` (Unix only, `#[cfg(unix)]`): a lock-free cross-process `Channel` backed by `mmap(MAP_SHARED)` SPSC ring buffers and `UnixStream` wakeup sockets, exposed through `channel.shmPair` / `channel.shmCreate` / `channel.shmAttach` and `rutis_channel_*`.

---

## 1. Handle Space, Error Envelopes, and Codegen

### 1.1 Unified Handle Lifecycle

All host instances (`Host`), channel endpoints (`Channel`), and cancellation tokens (`Abort`) share one `uint64_t` handle registry; global operations take `RUTIS_GLOBAL_HANDLE` (`0ULL`). In JSON requests and responses, handles are encoded as decimal strings (such as `"1"`) to avoid 64-bit precision loss in dynamic languages.

- `rutis_drop(handle)` (or control-plane op `handle.drop`): idempotently releases any handle.
- `rutis_abort(abort_handle)` (or `abort.cancel`): immediately cancels a token created by `abort.create`.
- `rutis_handle_finalizer()`: returns a `void (*)(void *)` function pointer suitable for GC native finalizers (JVM/Kotlin, Python, V8); invoking it with `(void *)(uintptr_t)handle` calls `rutis_drop`.

### 1.2 Per-Call Structured `RutisError`

`rutis-ffi` does not use thread-local global error slots. Every fallible function accepts `RutisError **out_err` (nullable):

- When `out_err != NULL`, `*out_err` is cleared to `NULL` on entry.
- On failure, `rutis-ffi` heap-allocates a per-call `RutisError` and writes it to `*out_err`, allowing concurrent multi-threaded calls without error interference.
- Inspect and free errors with:
  - `uint32_t rutis_error_code(const RutisError *err)`: reads the stable numeric error code (`0` if `err == NULL`).
  - `const char *rutis_error_message(const RutisError *err)`: borrows the NUL-terminated error message (valid until `rutis_error_free`).
  - `const char *rutis_error_json(const RutisError *err)`: borrows the full JSON `ErrorEnvelope` (`code`, `kind`, `message`, `retryable`, optional `details`).
  - `void rutis_error_free(RutisError *err)`: frees the error object (safe no-op on `NULL`).

Numeric error codes are partitioned into 5 ranges (exported as `RUTIS_ERR_*` macros in `rutis_ffi.h`):

| Range | Macros and Codes | Domain |
| --- | --- | --- |
| `1001–1005` | `INVALID_OP (1001)`, `INVALID_PARAMS (1002)`, `INVALID_HANDLE (1003)`, `MODE_MISMATCH (1004)`, `ABORTED (1005)` | Dispatch, parameter validation, handle lookup, mode mismatch, and cancellation |
| `2001–2007` | `CONFIG_INVALID (2001)`, `HOST_START_FAILED (2002)`, `RECONCILE_FAILED (2003)`, `EDIT_FAILED (2004)`, `RELOAD_REFUSED (2005)`, `SHUTDOWN_TIMEOUT (2006)`, `HOST_CLOSED (2007)` | Host and loader lifecycle |
| `3001–3006` | `SERVICE_NOT_FOUND (3001)`, `NO_METHOD (3002)`, `BAD_ARGUMENT (3003)`, `REMOTE_THROWN (3004)`, `REENTRANT_CALL (3005)`, `BUFFER_TOO_SMALL (3006)` | Service invocation, event dispatch, and caller buffer sizing |
| `4001–4005` | `CHANNEL_CLOSED (4001)`, `CHANNEL_REJECTED (4002)`, `HANDSHAKE_FAILED (4003)`, `SHM_FAILED (4004)`, `RECV_TIMEOUT (4005)` | Channel transport, SHM setup, and receive timeouts |
| `5001–5002` | `INTERNAL_PANIC (5001)`, `INTERNAL_ERROR (5002)` | Caught FFI panics and internal errors |

### 1.3 Manifest Parity and `rutis-xtask codegen`

`crates/rutis-ffi/include/rutis_ffi.h` and `crates/rutis-ops/manifest.json` are generated directly from the Rust `rutis-ops` definitions, including ABI version, all 22 operation descriptors, JSON Schemas, and the SHA-256 digest `RUTIS_MANIFEST_DIGEST`:

```bash
# Regenerate C header, canonical manifest, and binding contract files
cargo run -p rutis-xtask -- codegen

# Verify generated artifacts match Rust sources in CI
cargo run -p rutis-xtask -- codegen --check
```

At runtime, callers can verify ABI version and manifest digest with `rutis_abi_version()`, `rutis_manifest_json()` (freed with `rutis_free_string`), and `rutis_call(0, "system.ping", "{}", &err)`.

---

## 2. Control Plane (`rutis_call` and Streams)

### 2.1 Zero-`Value`-Tree Unary Calls: `rutis_call`

```c
char *rutis_call(
    uint64_t handle,
    const char *op,
    const char *params_json,
    RutisError **out_err
);
```

- The `rutis-ops` dispatcher deserializes `&str` JSON directly into typed request structs and serializes typed responses directly to `String`, avoiding intermediate `serde_json::Value` tree allocations.
- Passing `NULL` for `params_json` defaults to `"{}"`. On success, `rutis_call` returns a heap-allocated NUL-terminated JSON string that the caller must free once with `rutis_free_string(ptr)`. On error, it returns `NULL` and writes `*out_err`.
- Including `"__abort": "<abort_handle>"` at the top level of `params_json` attaches cancellation to the call.

All 22 canonical operations (also exported as `RUTIS_OP_*` macros in `rutis_ffi.h`):

| Group | Operations | Handle | Mode | Purpose |
| --- | --- | --- | --- | --- |
| System & handles | `system.ping`, `abort.create`, `handle.drop` | `0` (global) | `call` | Return version/digest, create abort token, drop handle |
| Cancellation | `abort.cancel` | `Abort` | `call` | Cancel an abort handle |
| Channel setup | `channel.memoryPair`, `channel.shmPair`, `channel.shmCreate`, `channel.shmAttach` | `0` (global) | `call` | Create memory pairs, SHM pairs, or cross-process SHM endpoints |
| Channel close | `channel.close` | `Channel` | `call` | Close endpoint with `done`, `replaced`, or `rejected` |
| Host start | `host.start` | `0` (global) | `call` | Start an embedded `Host` and optional in-process runtime channel |
| Host control & inspection | `host.waitReady`, `host.reconcile`, `host.edit`, `host.reload`, `host.status`, `host.entries`, `host.diagnostics`, `host.check`, `host.openChannel`, `host.call`, `host.shutdown` | `Host` | `call` | Wait for runtimes, reconcile/edit/reload rows, inspect status/entries/diagnostics, dry-run check, open session channel, invoke services, shut down |
| Host events | `host.watch` | `Host` | `stream` | Subscribe to live loader, service, fiber, and kernel error events |

### 2.2 Server Streams: `rutis_stream_open` / `rutis_stream_next` and `rutis_stream`

Streaming operations (`OpMode::Stream`, such as `host.watch`) emit JSON `StreamFrame` objects: zero or more `{"type":"event","seq":N,"data":...}` frames followed by exactly one terminal `{"type":"end","seq":N,"outcome":"completed"|"cancelled"|"errored","error":...}` frame. Two consumption modes are provided:

- **Pull mode** (recommended for coroutines, event loops, and GC languages to avoid cross-thread callbacks into managed runtimes):
  1. Open with `RutisStream *st = rutis_stream_open(host, RUTIS_OP_HOST_WATCH, params_json, &err)`.
  2. Repeatedly call `char *frame = rutis_stream_next(st, timeout_ms, &err)` (`UINT64_MAX` waits indefinitely):
     - Non-`NULL`: JSON frame string; free with `rutis_free_string(frame)`.
     - `NULL` with `err == NULL`: stream has ended cleanly.
     - `NULL` with `err != NULL`: error or timeout (`RUTIS_ERR_RECV_TIMEOUT`).
  3. Free with `rutis_stream_free(st)`.
- **Push mode**: `rutis_stream(host, op, params_json, cb, userdata, &err)` blocks until stream completion and invokes `cb(frame_json, userdata)` synchronously for each frame (`frame_json` is borrowed only during the callback). Cancel from another thread with `rutis_abort(abort_handle)` after passing `"__abort"` in `params_json`.

---

## 3. Batched Binary Channel Data Plane (`rutis_channel_*`)

Any `Channel` handle (`channel.memoryPair`, `channel.shmPair`, `channel.shmCreate`, `channel.shmAttach`, `host.openChannel`, or `localChannel` from `host.start`) uses the same zero-JSON binary send/receive functions. `ManagedChannel` guards sender and receiver with independent mutexes so concurrent full-duplex send and receive threads do not contend.

Return convention: `0` on success, `1` on clean peer EOF, `-1` on error or timeout (details written to `*out_err`). `timeout_ms == UINT64_MAX` blocks indefinitely.

| Function | Semantics and Memory Behavior |
| --- | --- |
| `rutis_channel_send(ch, ptr, len, out_err)` | Sends one binary frame |
| `rutis_channel_send_batch(ch, packed_ptr, packed_len, out_count, out_err)` | Sends multiple `[u32_le len][bytes]...` packed frames in one FFI crossing; writes frames sent to `*out_count` if non-`NULL` |
| `rutis_channel_recv(ch, timeout_ms, out_frame, out_err)` | Receives one frame into Rust-allocated `*out_frame` (`RutisBytes`); caller frees with `rutis_bytes_free` |
| `rutis_channel_recv_into(ch, timeout_ms, out_buf, out_cap, out_len, out_err)` | Zero-allocation receive directly into caller buffer `out_buf[..out_cap]`; if `out_cap` is too small, leaves the frame unread in the channel, writes required size to `*out_len`, and returns `-1` with `RUTIS_ERR_BUFFER_TOO_SMALL (3006)` for zero-loss retry |
| `rutis_channel_recv_batch(ch, timeout_ms, max_frames, max_bytes, out_packed, out_err)` | Blocks up to `timeout_ms` for the first frame, then drains already-queued frames up to `max_frames` / `max_bytes` into `[u32_le len][bytes]...` without waiting to coalesce; caller frees `*out_packed` with `rutis_bytes_free` |
| `rutis_channel_try_recv_batch(ch, max_frames, max_bytes, out_packed, out_err)` | Non-blocking batch drain: returns `0` with `out_packed->len == 0` when open and empty, `1` on clean EOF |

Close with `rutis_call(ch, RUTIS_OP_CHANNEL_CLOSE, "{\"kind\":\"done\"}", &err)` and release the handle with `rutis_drop(ch)`.

---

## 4. In-Process `EventBus` and `HostDispatch` Fast Paths (`rutis_fast_*`)

`rutis_fast_*` operates directly on a running `Host` handle's kernel `Ctx` with no parallel FFI side-table:

### 4.1 Synchronous Events on `EventBus`

- `uint64_t rutis_fast_on_sync(host, event, cb, userdata, out_err)`: registers a synchronous listener on `host`'s `EventBus`; returns `listener_id >= 1`, or `0` on error.
- `int32_t rutis_fast_off(host, listener_id, out_err)`: withdraws the listener from `EventBus` immediately on the calling thread; safe to invoke reentrantly inside a listener callback.
- `int32_t rutis_fast_bail_into(host, event, payload, payload_len, out_buf, out_cap, out_len, out_err)`: runs synchronous `bail` dispatch and copies the first non-empty byte result directly into caller memory (`0` = result copied, `1` = no result, `-1` = error; writes required length to `*out_len` on `RUTIS_ERR_BUFFER_TOO_SMALL`).
- `int32_t rutis_fast_emit(host, event, payload, payload_len, out_err)`: enqueues onto the per-name FIFO queue for background dispatch; safe to invoke reentrantly inside a callback.

### 4.2 Unified Service Registration (`host_key(name)` and `as_any()` Downcast)

- `rutis_fast_service_register(host, service, cb, userdata, out_err)` / `rutis_fast_service_register_methods(host, service, methods_json, cb, userdata, out_err)`: constructs a `FastHostService` (`impl HostDispatch`) and registers it at `Ctx::provide_at(host_key(service), ...)`; declaring exported method names (e.g. `["now"]`) makes the service directly injectable and callable by cross-language runtime plugins (Bun/Python/Node/Go/Swift) and remote `Session` peers.
- `rutis_fast_service_call_into(host, service, method, payload, payload_len, out_buf, out_cap, out_len, out_err)`: resolves `host_key(service)` and downcasts via `HostDispatch::as_any().downcast_ref::<FastHostService>()` to invoke the callback directly without JSON serialization or async scheduling, copying the output into `out_buf`. For non-fast services (Rust, plugin, or remote), it falls back to `call_service` using JSON argument parsing on `payload`.
- `rutis_fast_service_unregister(host, service, out_err)`: withdraws the fast service from `Ctx`.

### 4.3 `RutisBytes` Ownership, Callback Threads, and Reentrancy

`RutisBytes` is `{ uint8_t *ptr; size_t len; size_t cap; }`:

- **Returned from Rust to caller**: `rutis_channel_recv`, `rutis_channel_recv_batch`, and `rutis_channel_try_recv_batch` write a Rust-allocated buffer to the output parameter when returning `0` with `len > 0`. Free it exactly once with `rutis_bytes_free(buf)` or pointer-based `rutis_bytes_free_ptr(&buf)` (which zeroes `*buf` for idempotency and avoids 24-byte struct-by-value ABI).
- **Returned from callback to Rust**: inside `RutisFastEventCb` or `RutisFastServiceCb`, allocate return payloads with `rutis_bytes_alloc(len)` or pointer-based `rutis_bytes_alloc_into(len, out_result)`, copy bytes into `buf.ptr`, write `*out_result = buf`, and return `RUTIS_FAST_OK (0)`. Ownership transfers to `rutis-ffi` on return; the callback must not free `buf`. When returning `RUTIS_FAST_NO_RESULT (1)` or a negative status, leave `*out_result` untouched (any buffer written is still freed by `rutis-ffi` to prevent leaks).
- **Borrowed inputs**: `payload`, `method`, and `frame_json` pointers are valid only for the duration of the callback; `userdata` must remain valid until unregistered.
- **Runtime threads and reentrancy**: `rutis-ffi` owns a shared multi-thread Tokio runtime. `rutis_fast_bail_into` and direct `FastHostService` calls via `rutis_fast_service_call_into` run callbacks synchronously on the calling thread. `rutis_fast_off` withdraws listeners synchronously on the calling thread (spawning async cleanup only if `Poll::Pending`). `rutis_call`, `rutis_stream_next`, and `rutis_stream` detect active Tokio contexts to avoid nested `block_on` panics, and every exported function catches panics into `RUTIS_ERR_INTERNAL_PANIC (5001)`.
- **Host handle lifecycle (`host.shutdown` vs `rutis_drop`)**: Call `host.shutdown` explicitly before `rutis_drop(host)` when you need a custom `deadlineMs`, explicit `killProcesses` control, or the structured `{clean, unfinished, stillRunning, waiting}` report. If a caller or language GC/finalizer calls `rutis_drop(host)` (or drops the last `ManagedHost` in Rust) without calling `host.shutdown` first, `rutis_drop` and `ManagedHost::drop` synchronously shut the host down (5 s cleanup deadline, wait for `own_processes_exit`, and `kill_own_processes` on timeout) so runtime subprocesses are never leaked and sibling hosts in the same process are unaffected.

---

## 5. Unix Shared-Memory Ring Channel (`rutis_bridge::pipe::shm`)

Available on Unix targets (Linux and macOS) only; SHM operations on Windows return `RUTIS_ERR_SHM_FAILED (4004)`.

### 5.1 Memory Layout and Limits

- Backed by an unlinked anonymous file mapped with `mmap(MAP_SHARED)`: a 4 KiB header followed by two 64-byte cache-line-aligned SPSC ring buffers (one per direction), defaulting to `DEFAULT_RING_CAP = 8 MiB` per direction (must be a power of two `>= 4096`).
- Maximum single frame payload is `ring_cap - 4` bytes (4-byte little-endian length prefix).
- Active traffic spins for `SPIN_ITERS = 2000` iterations with zero syscalls, falling back to two unidirectional `UnixStream` wakeup sockets when idle and to detect peer exit.
- `send_batch` writes all frames in a batch before executing a single atomic `write_pos` store and one wakeup check.

### 5.2 Rust API (`rutis_bridge::pipe::shm`)

- `pair()` / `pair_with_capacity(ring_cap)`: returns a connected `(Channel, Channel)` pair for in-process or post-`fork` use.
- `create_cross_process(ring_cap)`: returns `(host_channel, peer_shm_fd, peer_send_wake, peer_recv_wake)`.
- `attach_peer(shm_fd, send_wake, recv_wake)`: in the Rust API, `shm_fd` is borrowed only during `mmap` (caller closes it afterwards), while ownership of `(send_wake, recv_wake)` transfers into the channel.

### 5.3 Cross-Process C ABI Flow and File-Descriptor Ownership

Use `channel.shmCreate` and `channel.shmAttach` over `rutis_call`:

1. Host calls `rutis_call(0, RUTIS_OP_CHANNEL_SHM_CREATE, "{\"ringCapacity\":8388608}", &err)` (or `"{}"` for the 8 MiB default), receiving `{"hostChannel":"...","shmFd":N,"peerSendWakeFd":M,"peerRecvWakeFd":K}`.
2. Host passes the three peer descriptors to the child process (via inheritance or `SCM_RIGHTS`) and closes its own copies of those three peer fds after handoff.
3. Child calls `rutis_call(0, RUTIS_OP_CHANNEL_SHM_ATTACH, "{\"shmFd\":N,\"sendWakeFd\":M,\"recvWakeFd\":K}", &err)`, receiving `{"channel":"..."}`:
   - **Ownership of all three descriptors transfers into `channel.shmAttach`**: `shmFd` is closed automatically once `mmap` completes, and `sendWakeFd` / `recvWakeFd` are owned and closed by the channel. The child must not `close` any of the three descriptors after calling `channel.shmAttach`.
4. Both peers exchange binary frames with `rutis_channel_send*` / `rutis_channel_recv*`, close with `channel.close`, and release handles with `rutis_drop`.

---

## 6. Measured Micro-Benchmarks

Reproduce with:

```bash
cargo run --release -p rutis-ffi --example ffi_bench
```

Benchmark source: `crates/rutis-ffi/examples/ffi_bench.rs`. Measured on **Apple M4 (macOS `Darwin arm64`, `rustc 1.100.1`, `--release`)**, median of 5 timed runs after warmup with `std::hint::black_box` (`ringCapacity = 262144` for SHM rings, 64 B payloads for event and service calls):

| Benchmark | Median Latency | Latency (µs) | Throughput |
| --- | ---: | ---: | ---: |
| `rutis_call(0, "system.ping", "{}")` (zero-`Value`-tree control plane) | `319.9 ns/op` | `0.320 µs/op` | `3,126,417 ops/s` |
| `channel.memoryPair` `send` + `recv_into` (64 B, caller stack buffer) | `93.1 ns/op` | `0.093 µs/op` | `10,744,215 ops/s` |
| `channel.memoryPair` `send` + `recv_into` (4 KiB, caller stack buffer) | `176.7 ns/op` | `0.177 µs/op` | `5,659,630 ops/s` |
| `channel.shmPair` `send` + `recv_into` (64 B, caller stack buffer) | `86.2 ns/op` | `0.086 µs/op` | `11,605,192 ops/s` |
| `channel.shmPair` `send` + `recv_into` (4 KiB, caller stack buffer) | `192.8 ns/op` | `0.193 µs/op` | `5,186,027 ops/s` |
| `channel.shmPair` `send_batch` + `recv_batch` (64 × 64 B, amortized per frame) | `36.6 ns/frame` | `0.037 µs/frame` | `27,336,798 frames/s` |
| `rutis_fast_bail_into` (`EventBus` sync listener, 64 B) | `246.9 ns/op` | `0.247 µs/op` | `4,049,505 ops/s` |
| `rutis_fast_service_call_into` (direct `FastHostService`, 64 B) | `105.4 ns/op` | `0.105 µs/op` | `9,485,191 ops/s` |
| `rutis_call(host, "host.call", ...)` (JSON RPC to the same 64 B service) | `745.7 ns/op` | `0.746 µs/op` | `1,340,956 ops/s` |

Key comparisons:

- **Batch amortization**: `shmPair` 64 × 64 B batch takes `2341.2 ns/batch` (`2.341 µs/batch`), amortizing to `36.6 ns/frame` — **2.36×** faster per frame than single-frame 64 B `shmPair` (`86.2 ns/op`).
- **Fast binary service vs JSON RPC**: invoking the exact same `FastHostService` registered at `host_key("bench")` with an identical 64 B payload, `rutis_fast_service_call_into` (`105.4 ns/op`) is **7.07×** faster than JSON `rutis_call(host, "host.call", ...)` (`745.7 ns/op`).
