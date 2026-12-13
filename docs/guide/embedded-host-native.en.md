# Embedding a rutis Host in Go, Swift 6, and Kotlin

[中文](embedded-host-native.md)

The Go (`github.com/arcships/rutis/go/rutis/host`), Swift 6 (`RutisHost`), and Kotlin/JVM (`:rutis-host-ffi`) SDKs embed a full `rutis` host in-process over the unified 33-symbol `librutis_ffi` C ABI (see [C ABI and shared-memory channel](c-abi-and-shm.en.md)). Each SDK loads cross-language plugin rows, exports native host services, consumes `host.watch` streams, and operates binary `NativeChannel` endpoints.

---

## 1. Building and Locating `librutis_ffi`

Build the native library locally:

```bash
cargo build --release -p rutis-ffi
```

- **Go (cgo)**: Supported on `darwin` and `linux` (`//go:build cgo && (darwin || linux)`); Windows and `!cgo` builds compile a stub exporting `ErrUnsupportedPlatform`. Links `librutis_ffi` from `target/release` by default; pass `CGO_LDFLAGS="-L$DIR -Wl,-rpath,$DIR"` when using a custom `CARGO_TARGET_DIR`.
- **Swift 6 (`dlopen`)**: Requires zero Rust linker flags. Resolves `librutis_ffi.{dylib,so}` in order: explicit path → `RUTIS_FFI_LIB` → `CARGO_TARGET_DIR/{release,debug}` → repository `target/{release,debug}`.
- **Kotlin / JVM (JNA)**: Uses the same resolution order and pointer-based `rutis_bytes_alloc_into` / `rutis_bytes_free_ptr` helpers.

---

## 2. Go (`github.com/arcships/rutis/go/rutis/host`)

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

	// Declaring exported method names makes the Go service injectable by cross-language plugins.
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

## 3. Swift 6 (`RutisHost`)

Exported as product `RutisHost` in `Package.swift` under Swift 6 strict concurrency (`swiftLanguageModes: [.v6]`):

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

## 4. Kotlin / JVM (`:rutis-host-ffi`)

Located in `kotlin/rutis/rutis-host-ffi`; its contract constants (`RutisOpsContract.kt`) are generated and drift-checked by `cargo run -p rutis-xtask -- codegen`:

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

Live events are exposed as a cancellable Kotlin `Flow<HostWatchEvent>` via `host.watch(...)`, alongside `NativeChannel.memoryPair(ffi)` / `shmPair(ffi)` with `recvInto` and batched I/O.

---

## 5. Host Lifecycle, Release, and Process Cleanup

Go, Swift 6, and Kotlin implement the same release model:

- **Explicit shutdown (recommended)**: Call `Shutdown` / `shutdown` to inspect `{ clean, unfinished, stillRunning, waiting }`, then call `Close()` / `close()` / `drop()`.
- **Release without `shutdown()`**: Go `Close()` (plus GC finalizer), Swift `close()` / `drop()` / `deinit`, and Kotlin `close()` / `drop()` automatically issue `host.shutdown({"deadlineMs":5000,"killProcesses":true})` when the host has not been shut down yet, close `localChannel`, and call `rutis_drop` (which also synchronously shuts down and reaps that host's runtime subprocesses as a safety net).
