# 在 Go、Swift 6 和 Kotlin 中嵌入 rutis Host

[English](embedded-host-native.en.md)

Go（`github.com/arcships/rutis/go/rutis/host`）、Swift 6（`RutisHost`）与 Kotlin/JVM（`:rutis-host-ffi`）均通过统一的 33 符号 C ABI（`librutis_ffi`，见 [C ABI 与共享内存通道](c-abi-and-shm.md)）在应用进程内直接托管 `rutis` 宿主，加载跨语言插件、暴露原生宿主服务、消费 `host.watch` 生命周期事件并使用 `NativeChannel`。

---

## 1. 构建与定位 `librutis_ffi`

构建本地共享库（或静态库）：

```bash
cargo build --release -p rutis-ffi
```

- **Go（cgo）**：支持 `darwin` 与 `linux`（通过 `//go:build cgo && (darwin || linux)` 约束；Windows / `!cgo` 提供 `ErrUnsupportedPlatform` 占位以保证 `go build ./...` 通过）。默认从 `target/release` 链接 `librutis_ffi`，若使用外部 `CARGO_TARGET_DIR`，可通过 `CGO_LDFLAGS="-L$DIR -Wl,-rpath,$DIR"` 指定目录。
- **Swift 6（`dlopen`）**：零 Rust 链接参数，运行时按显式路径 → `RUTIS_FFI_LIB` → `CARGO_TARGET_DIR/{release,debug}` → 仓库 `target/{release,debug}` 顺序加载 `librutis_ffi.{dylib,so}`。
- **Kotlin / JVM（JNA）**：按显式路径 → `RUTIS_FFI_LIB` → `CARGO_TARGET_DIR/{release,debug}` → 仓库 `target/{release,debug}` 顺序加载，并使用指针版 `rutis_bytes_alloc_into` / `rutis_bytes_free_ptr`。

---

## 2. Go（`github.com/arcships/rutis/go/rutis/host`）

```go
package main

import (
	"context"
	"fmt"
	"time"

	"github.com/arcships/rutis/go/rutis/host"
)

func main() {
	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
	defer cancel()

	h, err := host.Start(ctx, host.StartOptions{
		Config: map[string]any{
			"id": "go-app",
			"runtimes": map[string]any{
				"bun": map[string]any{"project": "/path/to/app", "runtime": "/path/to/bun/rutis-bun"},
			},
			"rows": []map[string]any{
				{"id": "greeter", "name": "bun:./greeter.ts"},
			},
		},
	})
	if err != nil {
		panic(err)
	}
	defer h.Close()

	// 显式声明方法列表后，跨语言插件即可 inject: ["clock"] 并调用该 Go 服务
	if err := h.RegisterServiceWithMethods("clock", []string{"now"}, func(method string, _ []byte) ([]byte, error) {
		if method == "now" {
			return []byte("2026-12-13T10:00Z"), nil
		}
		return nil, host.ErrNoMethod
	}); err != nil {
		panic(err)
	}

	waitMS := uint64(15_000)
	if _, err := h.WaitReady(ctx, host.WaitReadyOptions{TimeoutMS: &waitMS}); err != nil {
		panic(err)
	}
	raw, err := h.Call(ctx, "greeter", "hello", []any{"Go"})
	if err != nil {
		panic(err)
	}
	fmt.Println(string(raw))
}
```

---

## 3. Swift 6（`RutisHost`）

在 `Package.swift` 中已导出产品 `RutisHost`（完全满足 Swift 6 严格并发检查）：

```swift
import RutisHost

let host = try RutisHost.start(config: .object(["id": .string("swift-app")])).host
defer { host.close() }

let token = try host.registerService("kv") { method, payload in
    Array("\(method):\(String(decoding: payload, as: UTF8.self))".utf8)
}

var buf = [UInt8](repeating: 0, count: 64)
let n = try host.callServiceInto(service: "kv", method: "echo", payload: Array("ping".utf8), into: &buf)
print(String(decoding: buf.prefix(n), as: UTF8.self)) // "echo:ping"

for try await event in host.watch(HostWatchOptions(loader: true)) {
    print(event)
    break
}
try host.unregisterService(token.name)
```

---

## 4. Kotlin / JVM（`:rutis-host-ffi`）

模块位于 `kotlin/rutis/rutis-host-ffi`，常量契约 `RutisOpsContract.kt` 由 `cargo run -p rutis-xtask -- codegen` 自动生成并校验：

```kotlin
import arcships.rutis.host.*
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.put

val ffi = RutisFFI.load()
RutisHost.start(
    ffi,
    HostStartOptions(config = buildJsonObject { put("id", "kt-app") }),
).use { host ->
    host.registerService("kv") { method, input ->
        "$method:${input.decodeToString()}".encodeToByteArray()
    }
    val reply = host.callService("kv", "echo", "ping".encodeToByteArray())
    println(reply.decodeToString()) // "echo:ping"
    host.unregisterService("kv")
}
```

支持通过 `host.watch(HostWatchOptions(loader = true))` 获取可取消的 Kotlin `Flow<HostWatchEvent>`，以及 `NativeChannel.memoryPair(ffi)` / `shmPair(ffi)` 的 `recvInto` 与批处理收发。

---

## 5. Host 生命周期、释放与防进程泄漏语义

Go、Swift 6 与 Kotlin 遵循统一的释放模型：

- **显式关停（推荐）**：调用 `Shutdown` / `shutdown` 获取 `{ clean, unfinished, stillRunning, waiting }` 报告，随后执行 `Close()` / `close()` / `drop()`。
- **未调用 `shutdown` 直接释放**：Go 的 `Close()`（含 finalizer 兜底）、Swift 的 `close()` / `drop()` / `deinit`、Kotlin 的 `close()` / `drop()` 在尚未关停时都会先发送 `host.shutdown({"deadlineMs":5000,"killProcesses":true})`，随后释放 `localChannel` 并调用 `rutis_drop`（`rutis_drop` 底层同样同步关停并清理该宿主自身的运行时进程），避免遗留子进程。
