# Embedding a rutis Host in Python, Bun, and Node

[中文](embedded-host-js-py.md)

The Python (`rutis.host`), Bun (`@arcships/rutis-bun/host`), and Node (`@arcships/rutis-host/ops-client`) SDKs run a full in-process `rutis` host over the unified 33-symbol `librutis_ffi` C ABI (see [C ABI and shared-memory channel](c-abi-and-shm.en.md)). Each SDK can reconcile plugin rows across runtimes, register native host services, stream `host.watch` lifecycle events, and transfer binary frames over `NativeChannel`.

---

## 1. Building and Locating `librutis_ffi`

Build the native library locally:

```bash
cargo build --release -p rutis-ffi
```

Library resolution order (shared across Python, Bun, and Node):

1. Explicit library path argument;
2. `RUTIS_FFI_LIB` environment variable (Node's N-API build script also reads `RUTIS_FFI_LIB_DIR` and `RUTIS_NAPI_ADDON`);
3. `CARGO_TARGET_DIR/{release,debug}/librutis_ffi.{dylib,so,dll}`;
4. Repository `target/{release,debug}/librutis_ffi.{dylib,so,dll}`.

For Node, compile the zero-dependency Node-API v8 shim once with `sh node/rutis-host/scripts/build-napi.sh` to produce `rutis_napi.node`.

---

## 2. Python (`rutis.host`)

Standard-library `ctypes` only (no extra dependencies):

```python
from rutis.host import Host, NativeChannel

with Host.start(
    config={
        "id": "py-app",
        "runtimes": {
            "bun": {"project": "/path/to/app", "runtime": "/path/to/bun/rutis-bun"},
        },
        "rows": [{"id": "greeter", "name": "bun:./greeter.ts"}],
    }
) as host:
    # Passing `methods` exports the host service to cross-language plugins via `inject: ["clock"]`.
    host.register_service(
        "clock",
        lambda method, _payload: b"2026-12-13T10:00Z" if method == "now" else b"",
        methods=["now"],
    )
    host.wait_ready(timeout_ms=20_000)
    print(host.call("greeter", "hello", ["Python"]))

    # Batched binary channel I/O
    left, right = NativeChannel.memory_pair()
    with left, right:
        left.send_batch([b"a", b"b"])
        assert right.recv_batch(timeout_ms=500) == [b"a", b"b"]
```

Primary exports: `Host`, `NativeChannel`, `AbortController`, `WatchStream`, `RutisFFIError`, `abi_version`, `manifest`, `ping`, `pack_batch`, `unpack_batch`.

---

## 3. Bun (`@arcships/rutis-bun/host`)

Uses `bun:ffi` plus a small `cc()` C trampoline (pointer-based `rutis_bytes_alloc_into` / `rutis_bytes_free_ptr`):

```ts
import { Host, NativeChannel } from '@arcships/rutis-bun/host'

const enc = new TextEncoder()
const dec = new TextDecoder()

using host = Host.start({ config: { id: 'bun-app' } })
host.registerService('kv', (method, payload) =>
  enc.encode(`${method}:${dec.decode(payload)}`),
)

const out = new Uint8Array(64)
const n = host.callServiceInto('kv', 'echo', enc.encode('ping'), out)
console.log(dec.decode(out.subarray(0, n))) // "echo:ping"

for await (const ev of host.watch({ loader: true, timeoutMs: 200 })) {
  console.log(ev)
  break
}
```

Primary exports: `Host`, `NativeChannel`, `AbortHandle`, `RutisFFIError`, `ERR`, `abiVersion`, `manifest`, `ping`, `packBatch`, `unpackBatch`.

---

## 4. Node (`@arcships/rutis-host/ops-client`)

Uses a zero-dependency Node-API v8 addon with `napi_threadsafe_function` delivery for background async emits:

```js
import { Host, NativeChannel } from '@arcships/rutis-host/ops-client'

const enc = new TextEncoder()
const dec = new TextDecoder()

using host = Host.start({ config: { id: 'node-app' } })
host.registerService('kv', (method, payload) =>
  enc.encode(`${method}:${dec.decode(payload)}`),
)
console.log(host.call('kv', 'echo', ['hello']))

const [left, right] = NativeChannel.memoryPair()
try {
  left.send(enc.encode('frame'))
  const buf = new Uint8Array(64)
  const n = right.recvInto(buf, 500)
  console.log(dec.decode(buf.subarray(0, n)))
} finally {
  left.drop()
  right.drop()
}
```

---

## 5. Host Lifecycle, Release, and Process Cleanup

All three SDKs enforce the same release contract as `rutis-ffi`:

- **Explicit shutdown (recommended)**: Call `host.shutdown({ deadlineMs, killProcesses })` (Python: `host.shutdown(deadline_ms=..., kill_processes=...)`) to inspect `{ clean, unfinished, stillRunning, waiting }`, then call `drop()` / `close()` or exit the `with` / `using` block.
- **Release without `shutdown()`**: Python `drop()` / `close()` / `__exit__` / `__del__`, and Bun/Node `drop()` / `close()` / `[Symbol.dispose]()` / `FinalizationRegistry` automatically invoke `host.shutdown({ deadlineMs: 5000, killProcesses: true })` if the host has not shut down yet, followed by `rutis_drop` (which itself synchronously shuts down and reaps that host's runtime subprocesses as a safety net).
