# Experimental Rutis C++20 host

[中文](README.md) · [Core decision and Rust FFI comparison](../docs/design-cpp-core-2026-12-30.en.md)

> **Experimental scope** This directory builds separately and is outside the release train. The protocol profile, package format, C++ API and native Rust entry may change. Keep existing applications on the released host. Only load trusted sources and libraries. In-process plugins share the host's privileges.
>
> [Acceptance and compatibility #1522](https://github.com/arcships/rutis/issues/1522) · [FTLC #1523](https://github.com/arcships/rutis/issues/1523) · [Upgrade recovery #1524](https://github.com/arcships/rutis/issues/1524) · [Native Rust #1525](https://github.com/arcships/rutis/issues/1525)

Start with the CMake build and its baseline tests. The resident FTLC frontend, project editor and preemptive scheduler have separate build entry points. Benchmark data describes the recorded environment only.

Start with [project creation, dependency installation, hot reload and delivery](packages.en.md). See the [standalone CMake extension example](examples/extension/main.cpp) for embedding.

[Rust plugins](rust.en.md) support in-process libraries via `rust-native:` and separate processes via `rust:`. Both ship prebuilt. Only Rust authors need the toolchain.

`rutis::Core` owns native plugin and service lifetimes. `rutis::Host` applies that same lifecycle to local processes and remote sessions. `rutis-host` is the CLI for this library. The C++ host builds without Rust archives, Cargo or legacy host processes. Existing releases still use their original pipeline.

## Build and verify

### Load C++ source plugins

The standard host resolves `cpp:counter`. See the [source guide](modules.en.md), [two C++ plugins and Python](examples/modules/rutis.json), [migration](examples/modules/updates/counter-v2.cpp) and [acceptance test](tests/modules.py). Only use check, dev, run or invoke with trusted code. FTLC compiles and links modules in the host process. CMake builds require a platform compiler and load temporary shared libraries. Reload replaces the module and affected consumers. Plugins migrate explicit snapshots.

`Host::inspect()` and the stdio `inspect` request show bindings, generations, methods, module files and resource counts. Use `Host::call_async` for application calls into native, process and remote services. Drive `poll` to receive replies. Synchronous plugin calls retain their wait-cycle checks. Inject an `Executor` into Core or Host. Alternatively run `python -B cpp/preempt/build.py --auto --entry cpp/src/main.cpp --workers 1 --spares 0 --out target/ftlc/modules-scheduler/rutis-host.exe` for a source host with the FTLC fiber scheduler. In-memory modules themselves have no automatic preemption points.

### FTLC development build

From the root of a trusted, complete checkout on Windows 11 x64, start with 64-bit Python 3.12+ and Git. The first run needs network access.

```powershell
python -B cpp/reproduce_ftlc.py
```

This copies the required sources into a fresh temporary directory, provisions [pinned tools](ftlc.lock.json) and test dependencies and runs the 21 Release host groups, integrity failures, resident edits, project compilation and single-worker scheduling. It extracts the SDK, calls two C++ plugins and one Python plugin, then runs the plugin workflow with the packaged tools. A skip or missing required result fails the run. No prior FTLC, MSYS2, Node, Go, CMake or Rust installation is required.

- Success prints `PASS verified upstream, tests and SDK` and the absolute ZIP path. Find `rutis-cpp-modules-win64.zip`, its `.sha256` sidecar, `build.log` and `report.json` under `target/ftlc-repro/`. The report includes tool versions, step timings, upstream digests before and after, raw frontend counters for the full pass and edits, fallback reasons and service replies. The script packages twice with different text line endings and compares the ZIP hashes. Only the regular host ships. The separate development hosts and scheduler builds are tested in temporary storage.
- `--host-only` omits the separate compiler experiments. After a successful run, `--offline` rebuilds and retests from the verified downloads and npm cache. Select or transport the cache with `--cache PATH` (default `target/ftlc-repro/cache`). Local network tests still run offline. Each build starts without previous compiler output and leaves the checkout's `node_modules` alone.
- [FTLC 0.4.27](https://github.com/rysana-os/ftlc/releases/tag/0.4.27) uses commit `7e7f8b3c66b0788b1460b643a3eeab1c93bbea28`. Downloads and cache hits are checked by SHA-256. For the source digest, sort files under `src/` and `LICENSE` by relative path. Hash the sequence of lowercase SHA-256, two spaces, UTF-8 path with forward slashes and LF for each file. Patches apply only to private copies. On `SHA-256 mismatch`, quarantine the named cache entry and fetch it again from a trusted upstream. Keep the lock intact.
- Redistribute the SDK with the Rutis `LICENSE`, [FTLC MIT notice](https://github.com/rysana-os/ftlc/blob/7e7f8b3c66b0788b1460b643a3eeab1c93bbea28/LICENSE) in `FTLC-LICENSE`, `docs/apache-2.0.txt` and [OpenSSL license](https://openssl-library.org/source/license/) in `OPENSSL-LICENSE`. The host embeds a modified compiler. The standalone compiler, test interpreter, Node and Go toolchains stay outside the SDK.

#### Manual development build

The Windows FTLC build loads OpenSSL on demand for networking. Place a matching pair of `libcrypto-{3,4}-x64.dll` and `libssl-{3,4}-x64.dll` beside the executable or set `$env:RUTIS_OPENSSL_DIR='C:\msys64\ucrt64\bin'` to a trusted absolute directory. The remote Python tests need `websockets>=15`. The WSS test requires `openssl` on PATH.

Run `.\cpp\build_ftlc.ps1` from the repository root. Windows x64 builds require FTLC 0.4.27, matching sources, Python 3.10+ and Git. The script checks `FTLC`, `target/ftlc/toolchain/ftlc.exe` and then PATH. Override with `-Compiler`. Sources default to `target/ftlc/toolchain/upstream` or set `FTLC_SOURCE`. Use `-WithoutModules` for a minimal build supporting prelinked plugins and external runtimes with just the FTLC binary and PowerShell.

```powershell
.\cpp\build_ftlc.ps1
.\target\ftlc\bin\rutis-host.exe --version
python cpp/build_ftlc.py --test
python cpp/build_ftlc.py --release --out-dir target/ftlc/release --test
```

Defaults are `-std=c++23 -O0 -j4 --cache=off`. Release uses `-O3`. Each invocation compiles the full host, including after a single-function change. On Windows run `python -B cpp/bench/ftlc_build.py` for compiler and first-call timing. See the [measurements](bench/ftlc.en.md).

### Experimental preemption for native plugins

Run `python -B cpp/preempt/build.py --auto --test --workers 1 --spares 0` to verify automatic scheduling. The compiler selects interruptible loops and restricts migration when callbacks access thread-bound state. See [scheduling inference](preempt/auto.en.md) and [single-worker results for pipes, disk, DNS, connections, locks and libraries](preempt/extended.en.md).

`--auto` learns the duration of eligible third-party DLL imports. Frequent short calls can run directly on the worker after warmup. The first unexpected stall can then block that worker. Use `--foreign-mode guarded` for isolation from the outset. See [coverage, thread affinity and sporadic blocking measurements](preempt/learning.en.md).

Use `--async` for FTLC interrupts, cross-thread fiber migration, work stealing and bounded compensation for blocked workers. See [requirements, limits and comparisons](preempt/async.en.md).

On Windows x64, run `python -B cpp/preempt/build.py --test --workers 1` to build the dedicated FTLC and run the infinite-loop regression. The compiler inserts scheduling checks into loops in selected sources. The host multiplexes stackful coroutines over a bounded set of workers. Regular builds keep the original thread pool. See [usage, limits and measurements](preempt/README.en.md).

### Project-wide FTLC function discovery

On Windows x64, run these commands from the repository root, then edit function bodies in `cpp/src` or `cpp/include`. The development host retains the AST, type tables and call graph. For a supported edit in `cpp/src`, it rechecks, compiles and switches just that function in process, then reclaims its prior AST, machine code and literals known to stay local. Strings whose addresses may escape remain pinned. Header changes require a full check. Logs show `mode=body` for a single body and `mode=full` for a complete pass. No function registration is needed. Use trusted code only. See [coverage, errors and measurements](bench/project.en.md).

Agents can [edit resident source directly](bench/buffers.en.md) in a trusted `--project --stdio` session. Opening a file acquires exclusive write access until release. Each accepted edit writes to the file before publication.

```powershell
python -B cpp/project/build.py
.\target\ftlc\project\rutis-project.exe dev cpp/resident/example --project
```

### Resident FTLC development host

On Windows x64 start the [resident development host](bench/resident.en.md). Save `transform.cpp` or `unavailable.cpp` to compile, verify and reload in the same process. Use trusted code only. See [usage and diagnostics](../docs/design-cpp-resident-2026-12-28.en.md).

```powershell
.\target\ftlc\resident\rutis-host-ftlc.exe dev cpp/resident/example --resident
```

### CMake static library and compatibility testing

Use CMake 3.22 or later, a C++20 compiler and OpenSSL development files.

```sh
cmake -S . -B target/cpp -DCMAKE_BUILD_TYPE=Release
cmake --build target/cpp --config Release --parallel 3
ctest --test-dir target/cpp -C Release --output-on-failure
cmake --install target/cpp --config Release --prefix target/rutis-cpp
```

Use `-S cpp` for a standalone build. Pass `-DBUILD_TESTING=OFF -DRUTIS_EXAMPLES=OFF` for just the host and library. Local Windows verification used MSYS2 UCRT64 GCC 16.2 and Ninja. Put the UCRT64 bin directory first on PATH and pass `-G Ninja`. MinSizeRel uses `-O2` on MinGW GCC 16.2.0 to avoid a linker error with its static libstdc++.

The core test reads `specs/config-schema/cases.json` in this repository. Python 3.12 or later enables embedding, local calls and watcher tests. Go 1.24 or later builds the existing weather fixture. To enable the Node 22+ interop test, run this command at the repository root before configuring CMake.

```sh
npm ci --prefix node/rutis-runtime --omit=dev --ignore-scripts --no-audit --no-fund
```

## What developers see

**FTLC users** see this output from the version check above.

```text
rutis-host 0.26.0-experimental (C++, protocol 5)
```

A missing compiler produces `FTLC not found. Supply --compiler path/to/ftlc or set FTLC.` On Windows, FTLC exposes a POSIX interface for spawning children. The host also handles drive-qualified paths.

**C++ application authors** can run `target/rutis-cpp/bin/rutis-example` with only native C++ plugins. Replacing the greeting service restarts its consumer.

```text
Hello, Ana!
Hej, Ana!
```

The [example](examples/native/main.cpp) also serves a Python plugin from native code. Add the installation prefix to the application's `CMAKE_PREFIX_PATH` and link with these lines.

```cmake
find_package(rutis CONFIG REQUIRED)
target_link_libraries(app PRIVATE rutis::rutis)
```

Drive the graph from one owner thread. Use `Core::reconcile_async(plugins)` and call `Core::poll()` on each loop turn. With a `Host`, call `load(file)` and keep driving `poll(timeout)`. Check the row state or published services before calling a plugin. During `starting` the new services stay private. Changing `revision` replaces a native implementation.

Native config validation, `apply`, lifecycle notifications, timers, service calls and automatic cleanup run on workers. Each generation runs its callbacks serially. Independent plugins and separate generations can overlap. Capture `Context` by value. Its graph operations go through the owner. Keep polling and avoid holding a shared lock across calls. An expired context throws `plugin context expired`. Required consumers stop before their providers. Optional bindings are snapshots.

```cpp
// Once greeter is published, submit on the owner and keep the handle.
auto reply = host.call_async("greeter", "hello", rutis::Json::array({"Ana"}));
// In the application loop, drive all plugins and inspect the result when ready.
while (!reply->done.load()) host.poll(std::chrono::milliseconds(10));
auto greeting = reply->get();  // "Hello, Ana!" or the service exception
```

For native services, `call_async` returns immediately on both Core and Host. Pending `get()` throws `call pending`. A generation accepts up to 16 outstanding calls, then returns `native service queue full`. The worker pool grows to 64 threads and keeps at most four idle. Host adapters, wire dispatch and application event handlers registered with `Host::on` still use the owner.

Synchronous native calls pump the loop and default to a one-second deadline. `Host::set_call_timeout` changes it, with zero disabling it. Explicit `reconcile_transactional` waits for native candidates for up to one second before rollback. The convenience methods `reconcile`, `settle` and initial `Host::load` allow short startup work to finish. They can return with pending rows. Use `poll` for a nonblocking turn.

**Plugin authors** can use this checkout's Python SDK in PowerShell. Plugins execute local code. Run only projects you trust.

```powershell
$env:RUTIS_PYTHON_PATH = "$PWD/python/rutis"
$bin = "$PWD/target/rutis-cpp/bin"
& "$bin/rutis-example.exe" cpp/examples/native/rutis.json
& "$bin/rutis-host.exe" check cpp/examples/local/rutis.json --strict
& "$bin/rutis-host.exe" dev cpp/examples/local
```

The first program calls the Python welcome service, which calls the in-process C++ service. Its output is

```text
["Hello, Ana!","Hello, Bo!"]
```

`dev` reads `rutis.dev.json` or `rutis.json` in the directory. With neither file present it also recognizes common Python project names, package entry points and Node or Bun index files. Use explicit rows for custom layouts. Edits to `greeter.py` or the example configuration reload after 500 ms without changes. Use `run <file> --watch-config` to watch only the configuration. Changing greeting to the number 7 keeps the previous configuration and prints this line.

```text
rutis-host: reload rejected: greeter: config: greeting should be a string, got 7; nothing changed
```

**Host operators** can use `invoke <service.method> <JSON argument array> [config]` for a single start, call and shutdown. For a persistent process, use `run <file> --stdio` and send one JSON object per line. The host replies with JSON prefixed by `rutis> ` at startup and after each request. The local example accepts this request.

```text
{"op":"call","target":"welcome.everyone","args":[["Ana","Bo"]]}
rutis> {"ok":true,"value":["Hello, Ana!","Hello, Bo!"]}
```

Other requests include `{"op":"status"}`, `{"op":"reload","refresh":["greeter"]}` and `{"op":"shutdown"}`. Calling an absent service produces this error.

```text
rutis> {"error":"service absent is not available","ok":false}
```

**Runtime integrators** can register an additional prefix in the embedding application. This example reuses the Python launch command, entry resolution and watched paths. A row named `custom:welcome` will load the Python module `welcome`.

```cpp
rutis::RuntimeRegistry registry;
registry.add("custom", registry.at("py"));
rutis::Host host({}, registry);
```

Registering it twice throws `duplicate runtime: custom`. A custom adapter returns a `RuntimePlan` containing the entry, candidate commands and watched paths. Each command must implement local protocol 5. A separate in-memory transport test covers handshake, mount, invocation and disposal. An incompatible version throws `memory: incompatible session, expected protocol 5`.

## Embedding API changes

`rutis::Json` now aliases [`rutis::Value`](include/rutis/value.hpp). It preserves the object initialization, arrays, accessors, parsing and serialization used here. Recompile embedders and migrate any direct uses of nlohmann extensions. Configuration edits preserve key insertion order. Sessions carry live references as distinct internal types. Parsed JSON objects cannot create these handles. Direct JSON serialization of one throws `cannot serialize a live reference as JSON`.

## Checking and reloading

- Declare native service methods with `Plugin::provides`, for example `p.provides = {{"greeter",{{"hello","sync"}}}};`. Omitted declarations are treated as dynamic. `check` reads declarations in independent sessions and skips every plugin's `apply`. Reports distinguish absent services in `missing`, unavailable providers in `blocked` and possible runtime announcements in `dynamic`. Strict checks reject unconfirmed dynamic dependencies. Module imports can still execute top-level code.
- `Host::load(file)` reuses previously described code. After a source edit, use `Host::load(file, {"greeter"})`. Fresh processes describe targeted rows and new or changed entries. Unaffected rows retain their instances. Configuration edits reuse processes. If different rows use different versions of the same runtime, additional status keys end in `@version`. The host retires each process after its last row leaves.
- `Host` uses `Core::reconcile_transactional` to retain the old instances through candidate validation and persistence. Success retires them in reverse startup order. Changes schedule only affected required consumers. `Core::rows_checked()` counts queue visits. A full configuration still requires parsing, declaration checks and comparing all rows. Direct `Core::reconcile` keeps individual failures visible in diagnostics.
- [Earlier lifecycle measurements](bench/README.en.md) cover startup, dependency chains, config edits, source refresh, rollback and process tree memory.

## Nodes and remote runtimes

**Host operators** set the same high-entropy secret in `RUTIS_TOKEN_DEVICES` on the listener and `RUTIS_TOKEN_OFFICE` on the dialer. The variable uses the uppercased connection row id with hyphens replaced by underscores. Keep credentials in the process environment. Save one `rutis.json` per machine and start `rutis-host run` on office first, then main. Substitute a hostname covered by the certificate.

```json
{
  "id": "office",
  "listen": [{"name":"public","address":"0.0.0.0:7443","cert":"server.pem","key":"server.key"}],
  "runtimes": {"py": {}},
  "rows": [{"id":"devices","name":"rutis-host/listen","config":{"listener":"public"}}]
}
```

```json
{
  "id": "main",
  "rows": [
    {"id":"office","name":"rutis-host/dial","config":{"address":"wss://office.example.com:7443/rutis"}},
    {"id":"scanner","name":"office:py:scanner","config":{"dpi":300}}
  ]
}
```

The listener prints `rutis-host: listening on public 0.0.0.0:7443` and then `devices: connected main`. The dialer prints `office: connected`. With port 0 the log gives the actual port. A missing listener token produces `rutis-host: devices: set RUTIS_TOKEN_DEVICES`. Plain WS is limited to loopback. Use WSS elsewhere. Set `RUTIS_CA` on the dialer to a PEM file for a private CA. Grant access only to trusted nodes. They can call shared services, register event listeners and ask the host to run installed modules.

**Plugin authors** install the Python module `scanner` on office beforehand. A node resolves it using a runtime configured on that host. To dial a standalone language runtime use the same connection row with the entry `office:scanner`. See the [node guide](../docs/guide/nodes.en.md). Omit the scanner row to share existing services only. Services can pass through an intermediate node. Isolated and instance services and `rutis/loader` stay local. Node events travel one hop. Apps with their own plugins can connect to the listener. After a successful handshake a replacement with the same id on the same row closes the old session with code 4002. Disconnect removes services and listeners. Consumers wait for reconnection. In-flight calls are never replayed.

**Embedders** drive `Host::poll` on the owner thread and inspect `connections` and `listeners` in `status()` for asynchronous readiness. Retry doubles from 0.5 seconds to a base of 30 seconds with ±20% jitter. A stable session of 60 seconds resets it. Authentication failures wait 30 seconds. A protocol mismatch stops dialing. Heartbeats default to 10 seconds with a 30-second timeout. Set both values in milliseconds with `RUTIS_HEARTBEAT=10000,30000`.

Other threads may submit `Core::dispose`, `restart`, `update`, `request_stop` or `Host::request_stop`. Dispose and restart signal cancellation immediately. Concurrent disposals share one completion. Read `error` after `done.load()`. A config update validates the affected native consumers against private services. Failure leaves their old generations running. There is no distributed atomic commit across nodes.

Disposal withdraws services, cancels pending calls with `plugin cancelled` and waits for that generation's callbacks before running cleanup in reverse order. Long-running code should check `ctx.cancelled()`. After a 100 ms native shutdown grace period the old mailbox closes. A late return can release its own resources without publishing to the new graph. Use owning captures for resources that may outlive shutdown. An uncooperative callback can keep a worker and its dependencies alive indefinitely. Shared locks, CPU exhaustion and process crashes require separate isolation. See the [blocked plugin tests](tests/async.cpp).

## Compatibility

- Local sessions use protocol 5 over loopback TCP with a one-time credential. C++, Python, Node and Go were tested locally. Bun and Swift launch adapters are unverified. Go and Swift use explicit `binaries`. Directory scanning and idle process retirement are unavailable.
- Instances are activated with `create_instance(group, id, parent)`, inspected with `status()`, called with `call_instance` and closed with `close_instance`. IDs are unique in the host. Templates stay dormant until activated. Each active copy has its own declared service labels and can use its parent's services. Closing a parent closes its subtree.
- Local protocol 5 supports synchronous and asynchronous calls, callbacks, proxies and selected tagged values. Peers that negotiate `chunked` can transfer frames larger than 16 MiB. The default reassembly limit is 256 MiB. `RUTIS_MAX_TRANSFER` is a positive byte count. `Host::set_call_timeout` opts into an explicit deadline. `--shutdown-timeout` and `RUTIS_SHUTDOWN_TIMEOUT` take seconds and default to 10.
- Native callers use `on`, `off` and `dispatch` for the shared event bus. `Context::effect` returns a copyable disposer. Explicit `Disposer::dispose()` waits for the shared cleanup result on the calling thread.
- In `run`, plugins injecting `rutis/loader` can use `create`, `update`, `remove`, `set_disabled`, `set_inject`, `set_isolate`, `rename_module`, `move_to`, `reload` and `status`. Creation and movement accept an optional parent and position. Embedders opt into persistence with `enable_config_edits(true)`. `load_layers` combines read-only row layers with the editable project. Edits check the previous disk contents and all active copies before committing. Avoid unloading your own row on its call chain.
- Rejected candidates restore the surviving instances and their bindings. Successful updates replace affected instances. The transaction cannot undo side effects on files, networks or shared objects, or recover a process that has crashed. Runtime exit policies include `no`, `on-failure` and `exit`. Automatic restart requires unchanged plugin declarations.
- Legacy Rust dylibs and Rust API compatibility, a separate control socket and type generation remain uncovered. The existing workspace and release pipeline are preserved.

See [regressions by guarantee](bench/guarantees.en.md) and [FTLC measurements](bench/framework.en.md).
