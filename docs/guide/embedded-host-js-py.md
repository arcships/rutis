# 在 Python、Bun 和 Node 中嵌入 rutis Host

[English](embedded-host-js-py.en.md)

Python（`rutis.host`）、Bun（`@arcships/rutis-bun/host`）与 Node（`@arcships/rutis-host/ops-client`）均通过统一的 33 符号 C ABI（`librutis_ffi`，见 [C ABI 与共享内存通道](c-abi-and-shm.md)）在当前进程内运行完整的 `rutis` 宿主，可以加载任意语言插件、注册原生宿主服务、订阅 `host.watch` 生命周期流，并直接使用零拷贝二进制通道。

---

## 1. 构建与定位 `librutis_ffi`

本地开发时构建动态库：

```bash
cargo build --release -p rutis-ffi
```

动态库查找顺序（Python / Bun / Node 一致）：

1. 显式传入的库路径参数；
2. 环境变量 `RUTIS_FFI_LIB`（Node 构建 N-API shim 时还支持 `RUTIS_FFI_LIB_DIR` 与 `RUTIS_NAPI_ADDON`）；
3. `CARGO_TARGET_DIR/{release,debug}/librutis_ffi.{dylib,so,dll}`；
4. 仓库根目录 `target/{release,debug}/librutis_ffi.{dylib,so,dll}`。

Node 额外使用零第三方依赖的 Node-API v8 C 适配层（`node/rutis-host/scripts/build-napi.sh`），执行 `sh node/rutis-host/scripts/build-napi.sh` 即可编译 `rutis_napi.node`。

---

## 2. Python（`rutis.host`）

仅依赖标准库 `ctypes`（无需安装额外 wheel）：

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
    # 声明 methods 后，跨语言插件可通过 inject: ["clock"] 注入并调用宿主服务
    host.register_service(
        "clock",
        lambda method, _payload: b"2026-12-13T10:00Z" if method == "now" else b"",
        methods=["now"],
    )
    host.wait_ready(timeout_ms=20_000)
    print(host.call("greeter", "hello", ["Python"]))

    # 零分配通道收发
    left, right = NativeChannel.memory_pair()
    with left, right:
        left.send_batch([b"a", b"b"])
        assert right.recv_batch(timeout_ms=500) == [b"a", b"b"]
```

核心导出：`Host`、`NativeChannel`、`AbortController`、`WatchStream`、`RutisFFIError`、`abi_version`、`manifest`、`ping`、`pack_batch`、`unpack_batch`。

---

## 3. Bun（`@arcships/rutis-bun/host`）

基于 `bun:ffi` 与内建 `cc()` C 跳板（统一使用指针版 `rutis_bytes_alloc_into` / `rutis_bytes_free_ptr`）：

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

核心导出：`Host`、`NativeChannel`、`AbortHandle`、`RutisFFIError`、`ERR`、`abiVersion`、`manifest`、`ping`、`packBatch`、`unpackBatch`。

---

## 4. Node（`@arcships/rutis-host/ops-client`）

基于 Node-API v8 零依赖原生扩展（支持跨线程 `napi_threadsafe_function` 异步事件回调）：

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

## 5. Host 生命周期、释放与防进程泄漏语义

三种语言与底层 `rutis-ffi` 遵循一致的释放契约：

- **显式退场（推荐）**：调用 `host.shutdown({ deadlineMs, killProcesses })`（Python：`host.shutdown(deadline_ms=..., kill_processes=...)`）获取 `{ clean, unfinished, stillRunning, waiting }` 报告，随后调用 `drop()` / `close()` 或离开 `with` / `using` 作用域。
- **未调用 `shutdown` 直接释放**：Python 的 `drop()` / `close()` / `__exit__` / `__del__`，以及 Bun 和 Node 的 `drop()` / `close()` / `[Symbol.dispose]()` / `FinalizationRegistry` 都会在句柄尚未关停时先触发 `host.shutdown({ deadlineMs: 5000, killProcesses: true })`，随后再调用 `rutis_drop`（`rutis_drop` 本身也兜底同步关停并终止该宿主自身的运行时子进程），确保不遗留孤儿进程。
