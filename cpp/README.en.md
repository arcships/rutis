# Experimental Rutis C++20 host

[Architecture audit and feature inventory](bench/architecture-audit.en.md) · [Implementation, migration and release criteria](../docs/design-cpp-transition-2026-12-31.en.md)

[Calling PyPI and npm packages in one process](embedded.en.md) · Optional CPython and Node.js host, isolation and measurements

[中文](README.md) · [Core decision and Rust FFI comparison](../docs/design-cpp-core-2026-12-30.en.md)

> **Experimental scope** This directory builds separately and is outside the release train. The protocol profile, package format, C++ API and native Rust entry may change. Keep existing applications on the released host. Only load trusted sources and libraries. In-process plugins share the host's privileges.
>
> [Acceptance and compatibility #1522](https://github.com/arcships/rutis/issues/1522) · [FTLC #1523](https://github.com/arcships/rutis/issues/1523) · [Upgrade recovery #1524](https://github.com/arcships/rutis/issues/1524) · [Native Rust #1525](https://github.com/arcships/rutis/issues/1525)

Start with the [CMake profiles](#cmake-build-profiles). The FTLC project editor has a separate build. The preemptive scheduler, fixed-function demo and modified garbage collectors are [archived](archive/README.en.md).

Start with [project creation, dependency installation, hot reload and delivery](packages.en.md). See the [standalone CMake extension example](examples/extension/main.cpp) for embedding.

[Rust plugins](rust.en.md) support in-process libraries via `rust-native:` and separate processes via `rust:`. Both ship prebuilt. Only Rust authors need the toolchain.

`rutis::Core` owns native plugin and service lifetimes. `rutis::Host` applies that same lifecycle to local processes and remote sessions. `rutis-host` is the CLI for this library. The C++ host builds without Rust archives, Cargo or legacy host processes. Existing releases still use their original pipeline.

## Build and verify

### Load C++ source plugins

The standard host resolves `cpp:counter`. See the [source guide](modules.en.md), [two C++ plugins and Python](examples/modules/rutis.json), [migration](examples/modules/updates/counter-v2.cpp) and [acceptance test](tests/modules.py). Only use check, dev, run or invoke with trusted code. Candidate packages ship the [pinned FTLC 0.6.2 module compiler](ftlc/release.json). The host launches it to compile trusted source, then maps and runs the returned machine code in process. The Windows development build embeds FTLC 0.4.27. Reload replaces the module and affected consumers. Plugins migrate explicit snapshots. The bundled compiler checks fields across calls and reuses eligible leaf functions. The host migrates graph snapshots by stable ID. See the [verified scope and examples](verification/README.en.md).

`Host::inspect()` and the stdio `inspect` request show bindings, generations, methods, module files and resource counts. Use `Host::call_async` for application calls into native, process and remote services. Drive `poll` to receive replies. Synchronous plugin calls retain their wait-cycle checks. Inject an `Executor` into Core or Host. Use a process when a blocked or faulty plugin must be stopped independently.

### FTLC development build

From the root of a trusted, complete checkout on Windows 11 x64, start with 64-bit Python 3.12+ and Git. The first run needs network access.

```powershell
python -B cpp/reproduce_ftlc.py
```

The script stages a clean copy, verifies [pinned dependencies](ftlc.lock.json), builds the Release host and checks 64 required test groups, invalid inputs and project edits. It unpacks the SDK, calls two C++ plugins and one Python plugin, and exercises the packaged author tools. A missing required result fails verification. The script provisions FTLC, Node, Go and test dependencies. CMake, MSYS2 and Rust are optional.

- Success prints `PASS verified upstream, tests and SDK` and the absolute ZIP path. Find `rutis-cpp-modules-win64.zip`, its `.sha256` sidecar, `build.log` and `report.json` under `target/ftlc-repro/`. The report includes tool versions, step timings, upstream digests before and after, raw frontend counters for the full pass and edits, fallback reasons and service replies. The script packages twice with different text line endings and compares the ZIP hashes. Only the regular host ships. The project editor runs in the temporary workspace.
- `--host-only` omits the project editor checks. After a successful run, `--offline` rebuilds and retests from the verified downloads and npm cache. Select or transport the cache with `--cache PATH` (default `target/ftlc-repro/cache`). Local network tests still run offline. Each build starts without previous compiler output and leaves the checkout's `node_modules` alone.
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

### Project-wide FTLC function discovery

On Windows x64, run these commands from the repository root, then edit function bodies in `cpp/src` or `cpp/include`. The development host retains the AST, type tables and call graph. For a supported edit in `cpp/src`, it rechecks, compiles and switches just that function in process, then reclaims its prior AST, machine code and literals known to stay local. Strings whose addresses may escape remain pinned. Header changes require a full check. Logs show `mode=body` for a single body and `mode=full` for a complete pass. No function registration is needed. Use trusted code only. See [coverage, errors and measurements](bench/project.en.md).

Agents can [edit resident source directly](bench/buffers.en.md) in a trusted `--project --stdio` session. Opening a file acquires exclusive write access until release. Each accepted edit writes to the file before publication.

```powershell
python -B cpp/project/build.py
.\target\ftlc\project\rutis-project.exe dev cpp/examples/development --project
```

### CMake build profiles

Use CMake 3.22+, a C++20 compiler and threads. A native application can build and install [Core alone](examples/core). Its CMake import is `find_package(rutis CONFIG REQUIRED COMPONENTS core)` with `rutis::core`.

~~~sh
cmake -S cpp -B target/core -DRUTIS_BUILD_HOST=OFF -DCMAKE_DISABLE_FIND_PACKAGE_OpenSSL=ON
cmake --build target/core --config Release --parallel 3
ctest --test-dir target/core -C Release --output-on-failure --no-tests=error
cmake --install target/core --config Release --prefix target/rutis-core
~~~

The standard Host adds project loading, sessions, builtin services and the executable. Use `-S cpp` for a standalone build or the repository root for the integrated build. These switches are independent within Host.

| Switch | Default | Effect |
|---|---|---|
| `RUTIS_NODES` | ON | Network links and TLS require OpenSSL development files. OFF retains local processes and custom channels. |
| `RUTIS_FTLC_DIR` | empty | Point to the output of `cpp/ftlc/build.py` to install the native compiler with Host. An empty value selects the system C++ compiler for local development. |
| `RUTIS_SOURCE_MODULES`, `RUTIS_RUST_NATIVE` | ON | C++ source plugins and trusted Rust dynamic libraries. Disable them separately. Prelinked services remain available. |
| `RUTIS_PYTHON`, `RUTIS_NODE`, `RUTIS_BUN`, `RUTIS_GO`, `RUTIS_SWIFT`, `RUTIS_RUST` | ON | Register individual process adapters. Install only the engines a project uses. |
| `RUTIS_INSTALL_TOOLS` | ON | Install author tools and templates. |
| `RUTIS_FFI` | OFF | Build the C application library and bindings. See the [binding setup](../docs/design-cpp-transition-2026-12-31.en.md). |
| `RUTIS_EMBEDDED_PACKAGES` | OFF | Additional [CPython and libnode executable](embedded.en.md), with separate dependencies. |

For candidate packages use the commands below. The first compiler build requires Python 3.12+, curl and network access. Use `--offline` with a populated `target/ftlc-cache` to repeat it. The Intel Mac bootstrap uses Clang from Xcode. For a local subset use `ctest --test-dir target/cpp -C Release --output-on-failure --no-tests=error`. CMake discovers available test tools at configure time. Use `-DBUILD_TESTING=OFF -DRUTIS_EXAMPLES=OFF` to omit tests and examples. The full check below also needs Git history, Python 3.12+, Node 22+, npm, Go 1.24+, Bun, the OpenSSL CLI and curl. Use a fresh build directory per toolchain.

~~~sh
python -m pip install "websockets>=15,<17" "psutil>=6,<8" "pyyaml>=6,<7"
npm ci --prefix node/rutis-runtime --omit=dev --ignore-scripts --no-audit --no-fund
npm ci --prefix node/rutis --ignore-scripts --no-audit --no-fund
python -B cpp/ftlc/build.py target/ftlc-native
cmake -S . -B target/cpp -DCMAKE_BUILD_TYPE=Release -DRUTIS_FFI=ON -DRUTIS_FTLC_DIR=target/ftlc-native
cmake --build target/cpp --config Release --parallel 3
cmake --install target/cpp --config Release --prefix target/rutis-cpp
python -B cpp/acceptance.py target/cpp --tier full --all --out target/cpp-evidence
~~~

On Windows use an MSVC developer shell or an MSYS2 UCRT64 shell with its bin directory first on PATH and Ninja. Specify `OPENSSL_ROOT_DIR` for a nonstandard installation. Bundling the runtime DLLs is separate from installing development headers. The [workflow](../.github/workflows/cpp.yml) adds author-specific checks including real crates, Swift, Kotlin and both type checkers. Missing required tests leave the acceptance report incomplete.

## What developers see

**Package authors** can run `target/rutis-cpp/bin/rutis-host invoke welcome.read '[]' cpp/examples/modules/rutis.json` with the Python SDK available. It prints `1`. The module backend in `inspect` is `ftlc-native`. Keep the adjacent `rutis-ftlc` executable and both FTLC notices when relocating the package. A missing compiler reports `missing bundled rutis-ftlc`. See [verification scope and reproduction](verification/README.en.md).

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
find_package(rutis CONFIG REQUIRED COMPONENTS host)
target_link_libraries(app PRIVATE rutis::host)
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

Application calls default to unlimited time. Use `Core::set_call_timeout` or `Host::set_call_timeout` for a deadline. Zero restores unlimited calls. A queued timeout can certify the work never started. A running call may already have changed external state. Check its outcome before retrying. `reconcile` and `settle` allow up to 500 ms for native progress. Initial loading can return with pending rows. A native update transaction waits up to 30 seconds for candidates. Use `poll` for one nonblocking Core turn.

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

Registering it twice throws `duplicate runtime: custom`. A custom adapter returns a `RuntimePlan` containing the entry, candidate commands and watched paths. Each command must implement local protocol 5. A separate in-memory transport test covers handshake, mount, invocation and disposal. A protocol 4 peer throws `memory: incompatible session, expected protocol 5, peer protocol 4, upgrade the peer SDK and rebuild the plugin`.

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

Consumers stop before their providers. The provider still sees its own generation during cleanup until the withdrawal step. Registered cleanup runs once in reverse order. Check `ctx.cancelled()` in long tasks. Shutdown shares one budget across the graph, 10 seconds by default. Inspect `Host::shutdown_report()` for unfinished steps or a forced exit. Capture late resources by value or shared ownership. A stuck native callback can retain a worker and resources after shutdown. See the [blocked task tests](tests/async.cpp) and [lifecycle tests](tests/lifetime.cpp).

## Compatibility

- Protocol 5 sessions cover Python, Node, Bun, Go, Swift and prebuilt Rust processes. Go and Swift support `binaries` or a trusted `dir`, demand start, idle retirement and `eager`. Kotlin is an application or device endpoint. See the [wire and platform matrix](../docs/design-cpp-transition-2026-12-31.en.md).
- Instances are activated with `create_instance(group, id, parent, with)`, inspected with `status()`, called with `call_instance` and closed with `close_instance`. IDs are unique in the host. Templates stay dormant until activated. Each active copy has its own service labels and can use its parent's services. Closing a parent closes its subtree.
- Local protocol 5 supports synchronous and asynchronous calls, callbacks, proxies and ten negotiated tagged values including Map and Set. Peers that negotiate `chunked` can transfer frames larger than 16 MiB. The default reassembly limit is 256 MiB. `RUTIS_MAX_TRANSFER` is a positive byte count. `Host::set_call_timeout` opts into an explicit deadline. `--shutdown-timeout` and `RUTIS_SHUTDOWN_TIMEOUT` take seconds and default to 10.
- Native callers use `on`, `off` and `dispatch` for the shared event bus. `Context::effect` returns a copyable disposer. Explicit `Disposer::dispose()` waits for the shared cleanup result on the calling thread.
- In `run`, plugins injecting `rutis/loader` can use `create`, `update`, `remove`, `set_disabled`, `set_inject`, `set_isolate`, `rename_module`, `move_to`, `batch`, `create_instance`, `close_instance`, `reload` and `status`. Creation and movement accept an optional parent and position. Embedders opt into persistence with `enable_config_edits(true)`. `load_layers` combines read-only row layers with the editable project. Edits check the previous disk contents and all active copies before committing. Avoid unloading your own row on its call chain.
- Rejected candidates restore the surviving instances and their bindings. Successful updates replace affected instances. The transaction cannot undo side effects on files, networks or shared objects, or recover a process that has crashed. Runtime exit policies include `no`, `on-failure` and `exit`. Automatic restart requires unchanged plugin declarations.
- Use `status`, `watch` and `call` with a running project. `types` generates contracts and `test` starts an isolated test host. The old Rust source API and native library ABI require migration. Existing releases retain their original kernel.

See [regressions by guarantee](bench/guarantees.en.md) and [FTLC measurements](bench/framework.en.md).
