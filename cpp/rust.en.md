# Rust plugins on the Rutis C++ host

[中文](rust.md)

The C++ host resolves `rust:name` to a precompiled native executable. Normal installation, tests, reload and bundling require no Cargo. Install trusted programs only. They run with the current user's permissions. Developer commands require Python 3.12+. Run these PowerShell examples in the unpacked Windows SDK. Use cpp/rutis.ps1 in a checkout or ./rutis in a Unix installation.

## In-process Rust and state migration

On macOS, authors need the matching `libstd-*.dylib` and Xcode command line tools. Cargo links the Rust standard library dynamically and the package carries that library and its digest. Consumers need no rustup. The standard library can remain resident while the plugin image must be releasable. [dyld keeps images with thread-local descriptors mapped](https://github.com/apple-oss-distributions/dyld/blob/main/common/MachOAnalyzer.cpp#L2677-L2690). Rebuild old single-file packages. If the plugin or a dependency still defines such storage, builds report `native Rust plugin contains thread-local storage, use rust: instead`. Use `rust:` for those plugins.

Use `rust-native:name` for trusted libraries sharing the C++ process, service graph and reload transaction. Keep `rust:name` for crash isolation. An update cannot switch the kind of an installed package.

Extract native-demo-sources.zip into demo next to the Windows SDK. The prebuilt demo requires Python 3.12+.

```powershell
$r = (Resolve-Path .\rutis.ps1).Path
$env:RUTIS_REGISTRY = (Resolve-Path ..\demo\registry).Path
& $r -C ..\demo\shop install --frozen
& $r -C ..\demo\shop test
& $r -C ..\demo\shop dev --stdio
```

Send these commands one per line in that session. Check the PID and compare snapshots before and after reload.

```json
{"op":"call","target":"textkit.pid"}
{"op":"call","target":"welcome.read"}
{"op":"call","target":"textkit.snapshot"}
{"op":"reload","refresh":["textkit"]}
{"op":"call","target":"textkit.snapshot"}
{"op":"inspect"}
{"op":"shutdown"}
```

welcome.read returns `18`. Both snapshots show stats.total equal to 1. Inspect reports rust-native in modules.textkit.backend and 2 in graph.textkit.state_version. In the unpacked offline bundle run `.\run.ps1 invoke welcome.read '[]'`.

Authors can run `new words --kind rust-native` for a standalone package or `plugin words --lang rust-native` in an app. Implement NativePlugin in words/src/lib.rs and use `export_native!(TextKit)`. Run `build words` or `build` inside the standalone project. Add --locked after generating Cargo.lock. Cargo emits a target-specific cdylib (DLL, SO or dylib). The build reads its manifest in a separate process. Use the common publication and installation commands below. Explicitly build locally edited Rust code. The dev host watches the resulting library. Installed packages use update. Other plugin edits never call Cargo.

Each generation owns its Rust types, allocations and pointers. Read the instance JSON snapshot with `ctx.state()?` and stage writes with `ctx.save(value)?`. Only successful calls commit writes. Preserve the snapshot at the same version. For schema changes bump STATE_VERSION and implement migration in NativePlugin. This example moves calls to stats.total.

```rust
const STATE_VERSION: u32 = 2;

fn migrate(previous: u32, state: Value) -> Result<Value> {
    match previous {
        0 => Ok(json!({"stats": {"total": 0}})),
        1 => {
            let n = state["calls"].as_u64().ok_or("bad v1 count")?;
            Ok(json!({"stats": {"total": n}}))
        }
        2 => Ok(state),
        _ => Err("unsupported state version".into()),
    }
}
```

Calls serialize per instance. The watcher defers and retries a busy generation. For installed dependency upgrades, migration or start failure retains the previous bindings, package tree and lock. See [upgrade recovery](packages.en.md#upgrade-failure-and-recovery). External side effects cannot be rolled back. Snapshots live only for this host session. Hooks and methods include start, call, event, stop, ctx.call, ctx.emit and ctx.cancelled. Never retain contexts, callbacks, thread-local destructors or running threads past a call. Ordinary unwinding panics become errors. Aborts and invalid memory access may kill the host. Supply external shared library dependencies separately on each target.

## Process plugin demo

Extract rust-demo-sources.zip to demo next to the SDK. These commands work without Rust.

```powershell
$r = (Resolve-Path .\rutis.ps1).Path
$env:RUTIS_REGISTRY = (Resolve-Path ..\demo\registry).Path
& $r -C ..\demo\shop install --frozen
& $r -C ..\demo\shop verify
& $r -C ..\demo\shop test
& $r -C ..\demo\shop invoke welcome.read
& $r -C ..\demo\shop dev --stdio
```

The invocation prints `18`. Send these lines to the development session.

```json
{"op":"call","target":"textkit.pid"}
{"op":"call","target":"welcome.read"}
{"op":"call","target":"textkit.calls"}
```

The Python welcome plugin calls C++ metrics, which calls Rust textkit. The input has three visible characters. The demo's 1.2.0 release deliberately adds 1, C++ doubles it, then Python adds 10, giving 18. Edit welcome.py or metrics/plugin.cpp, wait for reloaded and compare the PID and count. Send `{"op":"shutdown"}` to quit. textkit.read also calls the C++ counter. textkit.compatible uses semver. textkit publishes events to the C++ audit plugin.

## Build and publish a process plugin

Only authors building Rust artifacts need Cargo, rustc and a local linker. The SDK uses Rust 2021 with Rust 1.88 or newer. Generated modules have an independent workspace outside the original host dependency graph. Start with a separate registry directory.

```powershell
$r = (Resolve-Path .\rutis.ps1).Path
$env:RUTIS_REGISTRY = Join-Path $PWD "my-registry"
& $r new words --kind rust
& $r -C words build
& $r -C words test
& $r -C words publish
```

The project is words, with its module under words/words/. Implement the plugin in src/main.rs and put crate dependencies in Cargo.toml. The template uses unicode-segmentation. Commit sources, sdk, Cargo.toml, Cargo.lock, rutis.package.json, rutis.lock and rutis.json. Use `build --locked` in CI. In an app, use `plugin words --lang rust`, then `build words` to build only that local plugin.

- Explicit build invokes Cargo, producing bin/plugin.exe or bin/plugin, a manifest, notices and a source digest. The host watches the executable. Run build after editing Rust. A failed build leaves the previous executable available. Dev never compiles Rust.
- Publish checks module-local inputs, artifacts and platform, then writes an immutable platform package. Review third-party notices and required system libraries. Common license files from compiled dependencies are collected automatically. External dynamic libraries are not bundled. Changes to environment or path dependencies outside the module directory are not tracked.
- Change version in rutis.package.json for a new release, then build, test and publish. Update tests startup in a temporary copy and waits for running hosts to accept it. On rejection the old process, bindings, package tree and lock remain in use. Update again once a fix is published. Rust replacement starts fresh instances. Plugins own persistent storage. Replacing an upstream service can also recreate its dependents.

## Consume and deploy

```powershell
& $r new client
& $r -C client add 'words@^1.0.0'
& $r -C client invoke words.measure '["abc"]'
& $r -C client bundle
```

Installation wires services and resolves cross-language dependencies. The lock records platform, package and executable SHA-256, Cargo.lock digest, protocol and API versions. There are no install hooks. Set RUTIS_REGISTRY or --registry to select the directory registry. Publish per OS and CPU, distinguishing GNU and musl on Linux. Deployments include only the Rust executable and metadata. Sources, Cargo cache and registry stay behind. Extract and launch with `.\run.ps1`. FTLC embeds the C++ compiler. CMake builds need a C++20 compiler when using C++ source plugins. Python plugins require Python 3.12+.

## Process plugin SDK

- Start with `serve::<MyPlugin>()`. Implement Plugin's define, load, call and optional event and unload. Definition's provide, require, optional, on and schema drive both runtime declarations and --rutis-manifest.
- Each instance owns its Rust state. Protect mutable state and avoid holding locks across service calls. The process SDK uses loopback protocol 5 and plugin API 3. The frame limit is 16 MiB. Incoming active calls and outgoing pending requests each have a limit of 128. Worker threads can run concurrently. Use `Context::cancelled` in long operations. Effects clean up in reverse order. An unwinding panic becomes an error. An abort terminates the process.
- Declare asynchronous methods with `provide_async` and implement `call_async`. Use `ctx.wait` for a future with cooperative cancellation. Use `timeout` and `interval` for managed timers. Avoid blocking the timer worker. Use `call_arguments` and `event_arguments` for `Argument`, callbacks and remote references. Release retained references when done. The SDK supports emit, serial, bail, parallel and waterfall. See [rustlab](rust-sdk/examples/rustlab.rs) and the [Python integration](tests/rust_profile.py).
- SDK 1.1.0 publishes [two feature lists](rust-sdk/src/lib.rs). Use `Definition::needs` to reject an incompatible profile during discovery. A native plugin named lab asking for callbacks gets `lab: callbacks: unsupported by native Rust ABI 1, publish as a Rust process plugin`. Use an existing node to run a process plugin remotely. Direct WebSocket entry and the legacy Rust dylib ABI are outside this SDK.

| Capability | Process | Native ABI 1 |
| --- | --- | --- |
| Required and optional dependencies, synchronous calls, events, waterfall, cancellation | Yes | Yes |
| Async methods, managed timers, ten tagged values, named errors, callbacks and remote objects | Yes | No |
| Host-managed migration at a version change | No | Yes, explicit JSON snapshot |
| Crash boundary | OS process | Shares the host |
