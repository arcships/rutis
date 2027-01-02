# Rutis C++ distribution boundaries and cutover criteria

[中文](design-cpp-transition-2026-12-31.md)

Status: Candidate implemented, default switch pending review. 2026-12-31

Issue: [#1528](https://github.com/arcships/rutis/issues/1528) · [#1552](https://github.com/arcships/rutis/issues/1552) · [#1553](https://github.com/arcships/rutis/issues/1553) · [#1475](https://github.com/arcships/rutis/issues/1475) · [#663](https://github.com/arcships/rutis/issues/663) · [#183](https://github.com/arcships/rutis/issues/183)

## Where things stand

The [architecture audit](../cpp/bench/architecture-audit.en.md) reproduced nine admission differences with a green smoke suite. Authors also need to know which machine compiles a plugin. Operators need to know which version serves traffic after a failure. Applications, the CLI and the language bindings in this candidate share a single C++ lifecycle. Released entry points keep using Rust until the cutover criteria pass.

## What developers see

These [exact transcripts](../cpp/tests/transcripts.py) use a temporary project, an empty directory registry and a matching SDK. The `$` is a prompt. Successful commands print to stdout. Failing commands here print to stderr and exit 1.

### Plugin authors

Start in the SDK root with Python 3.12+ and a host with source modules and the Python adapter. Run the examples in order.

```console
$ python tools/rutis.py new demo
created demo (app)
$ python tools/rutis.py -C demo plugin counter
created cpp:counter
$ python tools/rutis.py -C demo test
PASS counter.json:1 counter.value
$ python tools/rutis.py -C demo invoke counter.next
1
$ python tools/rutis.py -C demo plugin counter
rutis: name already in use: counter
$ python tools/rutis.py -C demo plugin helper --lang py
created py:helper
```

The second creation conflicts with counter. The existing row and its configuration stay intact. Edit counter/plugin.cpp or choose another name. Authors need a project and plugin name. The [workflow test](../cpp/tests/workflow.py) uses the same template.

### Assemblers

Copy the [example directory](../cpp/examples/local) here as local. Put the SDK bin directory on PATH and point `RUTIS_PYTHON_PATH` at its python directory. The greeter row provides greeter.hello.

```console
$ rutis-host invoke greeter.hello '["Ada"]' local/rutis.json
"Hello, Ada!"
$ rutis-host invoke greeter.missing '[]' local/rutis.json
rutis-host: greeter has no method missing
$ rutis-host types missing.json
rutis-host: types: cannot open missing.json
$ rutis-host status local --timeout 1
rutis-host: no running host for this project and user
```

The caller misspelled the method. Use hello. The greeter row stays available. Supply an existing contract to export types. The last two errors belong to the project, with no row affected. `invoke` starts a one-shot instance. To query a running host, run `rutis-host run local/rutis.json` in another terminal and use the same project path. The new concept is the identity of the running host.

### Host owners

For prelinked C++ see the [minimal example](../cpp/examples/core/main.cpp). The producer registers a service and a cleanup callback. After root shutdown it prints

```text
answer=42 cleaned=1
```

For an application binding, set the library and Python package paths described below. This code registers a trusted host service. The app and plugins use the same method table.

```python
from rutis.host import Host, RutisFFIError

with Host.start(config={"id": "demo", "rows": []}) as host:
    host.register_service("echo", lambda method, data: b"handled " + data, methods=["ping"])
    print(host.call("echo", "ping", [7]))
    try:
        host.call("echo", "missing")
    except RutisFFIError as error:
        print(error.code, str(error))
```

```text
handled 7
3002 [3002 no_method] echo has no method missing
```

3002 means the target exists but the method is undeclared. Call ping or update both the declaration and implementation. Only this call fails. The host service is still available. Embedders own a host handle and must finish using borrowed buffers before returning from a callback.

### Operators

Continue with demo and the empty registry.

```console
$ python tools/rutis.py -C demo verify
verified rutis.lock
$ python tools/rutis.py -C demo add absent@1.0.0
rutis: no compatible package: absent (1.0.0)
$ python tools/rutis.py -C demo verify
verified rutis.lock
```

Check the directory registry and version constraint, then publish a compatible package before installing. No absent row was created. The lock still verifies. Keep the lock and content snapshots. Recovery requires no knowledge of the internal journal format.

## Decisions and boundaries

| Distribution | Default and responsibility | Reason |
| --- | --- | --- |
| [rutis::core](../cpp/include/rutis/core.hpp) | C++20 and threads. Values, dependencies, registration, generations, cleanup and native calls. Use `RUTIS_BUILD_HOST=OFF` to select only Core | Small applications can link precompiled services. Network, interpreter and compiler dependencies would raise the cost for every consumer |
| [rutis::host](../cpp/include/rutis/host.hpp) and rutis-host | Built by default. Projects, instances, sessions, bus, routing and processes. The CLI uses this Host | The host owns external resources. Duplicating lifecycle code in plugins or language adapters would lead to divergent failure handling |
| [Process adapters](../cpp/include/rutis/extension.hpp) | PYTHON, NODE, BUN, GO, SWIFT and RUST are registered by default with separate `RUTIS_` switches. NODES defaults on and needs OpenSSL | Demand launch preserves package compatibility. Rows sharing a process share its failure boundary. Use per_row for more isolation |
| Sources, native libraries and tools | SOURCE_MODULES, RUST_NATIVE and INSTALL_TOOLS default on. Turn unused capabilities off for a small distribution | Enabling a loader carries no startup compile requirement. A crashing native library can terminate the host |
| Application bindings and embedded engines | FFI and EMBEDDED_PACKAGES default off. The former lets an app load the host. The latter runs stock CPython and libnode in a separate host variant | These directions have different dependencies and failure boundaries. Use embedded engines only for trusted Windows x64 workloads. A cross-heap cycle is refused before mutation |
| [FTLC development build](../cpp/README.en.md) | Separate Windows tools. Module linking and project function refresh have independent tests | The source subset and affected targets must be understood. Arbitrary C++, native object relocation and hard real-time scheduling are outside the contract |

The [archive](../cpp/archive/README.en.md) can reconstruct the custom collectors, transparent preemption and fixed-function demonstration. Their build cost, pauses, maintenance burden and platform constraints exceed the regular distribution's scope. Keep the regression inputs. The engine patches stay out of shipped packages.

### Rules

1. Consumers stop first. Each generation withdraws only its own services and listeners. Early disposal and shutdown share one cleanup result. Later registrations unwind first. A rejected strict read or check waits for a usable dependency. Ordinary failures stay failed until a required dependency changes generation or an explicit restart occurs.
2. Application calls in `Core` and `Host` have no default deadline. Pass zero to `set_call_timeout` to restore that setting. Greeting defaults to 30 seconds and accepts zero for debugging. Cancellation in the queue can prevent execution. After dispatch, a timeout can leave an effect committed. Session failure and control timeouts never replay the operation. Cyclic synchronous waits return `SyncWaitCycle`. Native work needs cooperative cancellation. Put blocking external libraries in a process.
3. The shared shutdown budget defaults to 10 seconds. `--shutdown-timeout` takes seconds. Close admission before unloading rows. During cleanup existing contexts may emit until the unload reply. Embedders read clean and unfinished in `shutdown_report`. CLI exits are 0 for success, 1 for errors and 2 for exceeded shutdown deadlines. If startup or a call is stuck, the CLI can print `rutis-host: shutdown timed out during startup, call or cleanup`. In-memory rollback cannot undo process, network or disk effects.
4. Start with read-only `normalize`. Use `check` only on trusted projects because imports can execute code. Ordinary mode warns and skips offending duplicate or missing row IDs. `--strict` rejects them. Validate options even for unused runtimes. Validate all active copies, expressions and configuration layers before persistence. Check the last read file before overwriting. Closing a parent closes the subtree. Each instance owns its with parameters, scope and parent service fallback.
5. Local source edits and package upgrades have different recovery boundaries. An author's invalid file remains on disk. `status.last_reload` records the rejected phase and error, and `active_versions` identifies live versions. Success clears the rejection. A failed package upgrade before lock commit restores the installation tree and project bindings. A recovery failure reports `RollbackFailed` and both errors. Keep backups as described in [recovery](../cpp/packages.en.md). Runtime settings and project identity require a restart.
6. One owner thread drives `poll` on each Host. Application bindings use a bounded queue across threads. Callbacks return to the calling thread. Disallowed reentry returns 3005. Attribute calls using the row, scope and generation from `Context::caller()`. Dynamic publication is allowed by default. Set `RuntimePolicy::undeclared` to refuse or allow_list and restrict node imports where needed. Trusted in-process code has host privileges. Process isolation primarily improves availability.
7. Observability defaults to off. Metrics keeps aggregates. Sampled retains at most 64 entries. Optional source_map records registration sites. Paths and payloads are hidden by default. Restart to change modes. Distinguish the current services from the latest failure in `inspect` and `diagnostics`.

### Protocol and language scope

On macOS each noninteractive child runtime has one additional `/bin/sh` process. It leads a private process group and runs a fixed command waiting for a pipe held by the host. If the host dies, the group leader terminates the group even when a plugin is blocked in a synchronous call. The host reaps the leader on normal shutdown. Interactive debugging and manifest probes do not use this helper.

Protocol 5 rejects versions 2 and 4 before load. Upgrade controllers, nodes and runtimes before reconnecting. Disconnect invalidates the old handles. Resolve services by name on the new session. Match offers and event declarations by generation. Send scoped fallback through `rows.default-scope` only to a peer that advertises it. Older peers need to declare scoped services during load. A route uses the intersection of negotiated capabilities. The regular frame limit is 16 MiB. With chunked negotiated, reassembly defaults to 256 MiB, adjustable with `RUTIS_MAX_TRANSFER`. See [the Rust guide](../cpp/rust.en.md) for that SDK's own limits.

| Participant | Reproducible checks | Scope |
| --- | --- | --- |
| Python, Node leaf and Cordis, Bun | Processes, five event modes, dependencies and reload. Eleven positive and negative tagged-value samples each for Python and Node. Bun reuses JS samples | Managed timers apply to leaf APIs. Cordis owns its native timers. A Promise that needs the event loop cannot be awaited synchronously |
| Go, Swift | Binary declarations, demand start, idle stop and eager mode. Seven tagged-value samples each | Discover only trusted directories. Shared names, dynamic publication and permissions are checked per session |
| Kotlin | JVM device endpoints, channels and embedding. Seven tagged-value samples | Run through an application or remotely. Desktop processes cannot exercise mobile backgrounding and recovery on real devices |
| Rust | Process plugins support ten tags, proxies, callbacks, async calls, five event modes and managed timers. Native ABI 1 accepts explicit state snapshots | Check native capabilities with `Definition::needs`. Publish both profiles per target |
| C++ | Values, registry, session forwarding and events. Prelinked plugins and optional source modules | The prelinked C++ API needs a matching toolchain. Live references cannot be persisted as JSON |

Tags are date, time, instant, datetime, bigint, bytes, decimal, uuid, map and set. Numeric and string keys stay distinct. If the receiving language would merge keys or members, reject the delivery and revoke only new grants from that batch. See [weather](../crates/rutis-bridge/src/runtime/testing/weather.expected.json), [node tests](../cpp/tests/wire_values.py) and [device checks](../cpp/ffi/tests/device.py). The [event grid](../cpp/tests/event_grid.py) exercises applicable cases as placed in all 49 ordered combinations of seven SDK participants, covering 92 distinct cases.

## Compatibility, installation and migration

### CMake and application bindings

Use CMake 3.22+, C++20, threads and OpenSSL when enabling nodes. On Windows use a developer prompt matching the target. From the repository root run

```sh
cmake -S . -B target/cpp -DCMAKE_BUILD_TYPE=Release -DRUTIS_FFI=ON
cmake --build target/cpp --config Release --parallel 3
cmake --install target/cpp --config Release --prefix target/rutis-cpp
```

For Node applications also configure `-DRUTIS_NODE_HEADERS=.../include/node`. Windows needs `-DRUTIS_NODE_IMPORT=.../node.lib` too. Windows TLS needs matching runtime libraries and licenses. See the [build guide](../cpp/README.en.md). Keep the entire prefix together. Exit the old app before switching. Add bin to PATH on Windows and configure the lib search path on Unix. Handles, buffers and callbacks belong to the library that created them.

| App | Changes for existing projects |
| --- | --- |
| Python | Add the SDK python directory to PYTHONPATH and set RUTIS_FFI_LIB to the absolute path to bin/rutis_ffi.dll, lib/librutis_ffi.so or lib/librutis_ffi.dylib. See [client.py](../cpp/ffi/tests/apps/client.py) |
| Node | Point RUTIS_NAPI_ADDON at rutis_napi.node alongside that library. Use share/rutis/bindings/node/rutis-host/src/ops-client.mjs. To launch Node plugins run npm ci --omit=dev --ignore-scripts in bindings/node/rutis-runtime. See [client.mjs](../cpp/ffi/tests/apps/client.mjs) |
| Bun | Use bindings/bun/src/host.ts and RUTIS_FFI_LIB. On Windows keep rutis_bun_ffi.dll alongside the library. List service methods at registration |
| Go | Use the host package in bindings/go with CGO_ENABLED=1. Point CGO_CFLAGS at the installed include directory and CGO_LDFLAGS at lib. Use `go build -tags rutis_cpp`. See [client.go](../cpp/ffi/tests/apps/client.go) |
| Swift | Compile bindings/swift/RutisHost with Swift 6 and `-I bindings/swift/CRutisFFI/include`. Link RutisHost and set RUTIS_FFI_LIB. See [client.swift](../cpp/ffi/tests/apps/client.swift) |
| Kotlin | Compile bindings/kotlin for JVM 17 with serialization, coroutines and JNA. Load RUTIS_FFI_LIB. See [Client.kt](../cpp/ffi/tests/apps/Client.kt) and [test dependencies](../cpp/ffi/tests/kotlin.lock.json) |

Here bindings means share/rutis/bindings. Run `python -B cpp/ffi/tests/matrix.py target/rutis-cpp --kotlin-cache target/kotlin-deps --fetch-kotlin --report target/bindings.json` to verify all six clients. The first fetch needs network access. Omit --fetch-kotlin for the populated cache. List a subset after the prefix to test fewer clients. A subset cannot satisfy full coverage. Update the clients with the application. Existing Rust plugin processes interact only through negotiated protocol features. Migrate Rust source API users to Host and plugin declarations. Rebuild legacy dylibs as [process or trusted native packages](../cpp/rust.en.md). Direct loading of the old ABI is unsupported.

### Embedding interface map

The [C header](../crates/rutis-ffi/include/rutis_ffi.h) and [operation catalog](../crates/rutis-ops/manifest.json) define the interface. All 33 exports share the rutis_ prefix. The table lists every suffix. Tests check symbols and execute all 22 operations. Release each transferred handle and result buffer exactly once through the same library. Bindings normally handle this.

| Code | Export suffixes or operations | Regression |
| --- | --- | --- |
| [abi](../cpp/ffi/abi.cpp) | abi_version, manifest_json, call, abort, drop, handle_finalizer, bytes_alloc, bytes_alloc_into, bytes_free, bytes_free_ptr, free_string, error_code, error_message, error_json, error_free | [ABI and catalog](../cpp/ffi/tests/abi.py) |
| [stream](../cpp/ffi/stream.cpp) | stream, stream_open, stream_next, stream_free | [Watch, cancellation and overflow](../cpp/ffi/tests/lifecycle.py) |
| [channels](../cpp/ffi/channels.cpp) | channel_send, channel_send_batch, channel_recv, channel_recv_into, channel_recv_batch, channel_try_recv_batch | [Interprocess handles and ring buffers](../cpp/ffi/tests/channel_process.py) |
| [fast](../cpp/ffi/fast.cpp) | fast_on_sync, fast_off, fast_bail_into, fast_emit, fast_service_register, fast_service_register_methods, fast_service_unregister, fast_service_call_into | [Clients](../cpp/ffi/tests/matrix.py) and [application](../cpp/ffi/application.cpp) |
| [operations](../cpp/ffi/operations.cpp) | system.ping, abort.create/cancel, handle.drop, channel.close/memoryPair/shmAttach/shmCreate/shmPair, host.call/check/diagnostics/edit/entries/openChannel/reconcile/reload/shutdown/start/status/waitReady/watch | [Entries](../cpp/ffi/tests/entries.py), [local runtimes](../cpp/ffi/tests/local_runtime.py) and ABI tests |

### Commands and cutover order

| Purpose | Entry points and effects |
| --- | --- |
| One-shot and existing host calls | `rutis-host invoke service.method '[1]'` starts a fresh instance. `rutis-host call --config PATH service.method 1` uses the running instance and accepts --pid. Check status before a stateful call |
| Check and change a project | `normalize` reads configuration, `compose` combines layers and `check --strict` checks declarations. `run --watch-config` waits for 500 ms of stability. Unix SIGUSR1 requests a reload. SIGHUP requests shutdown |
| Observe | `status PATH --json` reads a snapshot. `watch PATH --json` subscribes to changes. The client must run as the host user. --timeout takes seconds. Control frames have a 1 MiB limit. --stdio belongs to the controller that launched this instance |
| Develop and test | `dev DIR --debug` supports Python pdb, Node/Bun inspector and Go Delve. Keep pdb separate from --stdio. `test PLUGIN --channel CHANNEL` uses an isolated test host. `types DIR -o api.d.ts --python api.py` reads [contracts](../cpp/examples/contracts). Use --against to check deployed services |
| Manage projects | Use `python tools/rutis.py` for new, add, remove and upgrade. Setup prepares the JS runner. Build compiles local binary plugins. Bundle verifies the extracted copy. See the [package guide](../cpp/packages.en.md) |

1. Preserve the old distribution, original project, language locks, credentials configuration and a backup of application data. Record the response, data paths and post-shutdown state with the old host. Prevent concurrent writes by both versions.
2. Install the candidate in a separate prefix. Start with normalize and check. For an installed.from project run `python tools/rutis.py -C old migrate ../candidate`. Supply --pin for missing exact versions. Verify rutis.migration.json. For Cordis YAML use `import-cordis` with PyYAML and review its output separately. The host supplies the expression evaluator.
3. Run verify and install --frozen on the copy. Start the candidate, check its process tree, dependencies, bidirectional calls, updates and cleanup. Edit source directly. No function registration is needed. Editing other languages never launches Cargo. Process restart drops memory-only snapshots.
4. If the candidate fails, stop it, restore the data backup and switch back to the old launcher, directory and locks. Check the same application call and cleanup counts. Remove only the separate prefix created for this attempt. If the application wrote data, apply its own data rollback policy first.
5. The [locked project drill](../cpp/tests/cutover.py) uses the old Rust host with Node, Python and semver. Initial, migrated, rolled back and offline cold calls all return 42. A Python edit gives 43 and preserves the precompiled Rust process PID. The sample covers one data layout.

## Implementation and release criteria

Maintain this map against [#1528](https://github.com/arcships/rutis/issues/1528). Each row gives a starting regression. Consult the [guarantee table](../cpp/bench/guarantees.en.md) for detailed checks. Evidence and review determine the disposition of an issue.

| Issue | Acceptance scope | Starting regression |
| --- | --- | --- |
| [#1529](https://github.com/arcships/rutis/issues/1529) | Generations and shutdown | [lifetime.cpp](../cpp/tests/lifetime.cpp) |
| [#1530](https://github.com/arcships/rutis/issues/1530) | Retries and revocation | [event_frames.py](../cpp/tests/event_frames.py) |
| [#1531](https://github.com/arcships/rutis/issues/1531) | Call waits and cancellation | [interop.cpp](../cpp/tests/interop.cpp) |
| [#1532](https://github.com/arcships/rutis/issues/1532) | Listener revocation and cleanup | [event_frames.py](../cpp/tests/event_frames.py) |
| [#1533](https://github.com/arcships/rutis/issues/1533) | Event protocol and catalog | [event_matrix.py](../cpp/tests/event_matrix.py) |
| [#1534](https://github.com/arcships/rutis/issues/1534) | Old protocols, takeover and lost links | [node_faults.py](../cpp/tests/node_faults.py) |
| [#1535](https://github.com/arcships/rutis/issues/1535) | Configuration differences | [configuration.py](../cpp/tests/configuration.py) |
| [#1536](https://github.com/arcships/rutis/issues/1536) | Edits and persistence | [configuration.cpp](../cpp/tests/configuration.cpp) |
| [#1537](https://github.com/arcships/rutis/issues/1537) | Reload and versions | [reload.py](../cpp/tests/reload.py) |
| [#1538](https://github.com/arcships/rutis/issues/1538) | Groups, instances and cleanup | [subtrees.cpp](../cpp/tests/subtrees.cpp) |
| [#1539](https://github.com/arcships/rutis/issues/1539) | Process ownership and termination | [process_tree.py](../cpp/tests/process_tree.py) |
| [#1540](https://github.com/arcships/rutis/issues/1540) | Discovery and provider changes | [providers.py](../cpp/tests/providers.py) |
| [#1541](https://github.com/arcships/rutis/issues/1541) | Managed work and Rust profiles | [rust_profile.py](../cpp/tests/rust_profile.py) |
| [#1542](https://github.com/arcships/rutis/issues/1542) | Values and references | [protocol_values.cpp](../cpp/tests/protocol_values.cpp) |
| [#1543](https://github.com/arcships/rutis/issues/1543) | Custom channels | [channels.cpp](../cpp/tests/channels.cpp) |
| [#1544](https://github.com/arcships/rutis/issues/1544) | Application embedding | [matrix.py](../cpp/ffi/tests/matrix.py) |
| [#1545](https://github.com/arcships/rutis/issues/1545) | Caller identity, publication and isolation | [policy.cpp](../cpp/tests/policy.cpp) |
| [#1546](https://github.com/arcships/rutis/issues/1546) | Same-user control | [control.py](../cpp/tests/control.py) |
| [#1547](https://github.com/arcships/rutis/issues/1547) | Diagnostics and observability | [telemetry.cpp](../cpp/tests/telemetry.cpp) |
| [#1548](https://github.com/arcships/rutis/issues/1548) | Historical configurations, layers and patches | [patches.py](../cpp/tests/patches.py) |
| [#1549](https://github.com/arcships/rutis/issues/1549) | Ecosystem packages, locks and rollback | [ecosystem.py](../cpp/tests/ecosystem.py) |
| [#1550](https://github.com/arcships/rutis/issues/1550) | Developer tools and generated types | [contract_types.py](../cpp/tests/contract_types.py) |
| [#1551](https://github.com/arcships/rutis/issues/1551) | Cleanup location and negative cases | [embedding_output.rs](../crates/rutis/tests/core/embedding_output.rs) |
| [#1552](https://github.com/arcships/rutis/issues/1552) | Guarantees and evidence | [acceptance_test.py](../cpp/tests/acceptance_test.py) |
| [#1553](https://github.com/arcships/rutis/issues/1553) | Candidate cutover and rollback | [cutover.py](../cpp/tests/cutover.py) |

### Channels that still depend on the old kernel

- The [release train](release.en.md) and [package workflow](../.github/workflows/package.yml) still use Cargo for GitHub Release binaries, platform npm binaries and Python maturin wheels. Before cutover produce the corresponding packages from one candidate host and verify platform dependencies, licensing, signatures, installation and removal. Assess GNU, musl and Linux wheel compatibility tags separately.
- The crates.io core, bridge, loader, type generator, old SDK and dylib tooling keep their historical version contracts. C++ distribution uses CMake targets, C bindings and the new plugin SDK. Binary compatibility of the application bindings gives no Rust source compatibility.
- The npm JS and Bun packages, PyPI Python library, Go module tags, Maven JVM/Android and SwiftPM tags still belong to the existing train. Language runtimes connect through the protocol. Embedding also requires selecting the matching library. Mobile builds need target libraries and evidence from actual devices for connect, disconnect, background and resume. Desktop device fixtures exercise the protocol only.
- Business CLI, Agent, DSH and aimux-llm are outside the migration. Test them separately as downstream consumers.

### Admission criteria

```sh
node tools/check-guarantees.mjs --counts --self-test
python -B cpp/acceptance.py target/cpp --tier full --all --out target/evidence
python -B cpp/release_check.py target/evidence --report target/switch-review.json
```

The report lists missing or inconsistent automated evidence in `evidence_errors` and outstanding decisions in `pending_reviews`. The Actions review job fails on any evidence error. Either list blocks changing the default kernel.

The [full workflow](../.github/workflows/cpp.yml) also prepares actual SDKs, language tools, dependencies, per-platform consumer tests, 1,000 lifetime cycles, six application clients, 49 event pairs and at least one locked rollback. The commands above alone cannot supply multiple platforms. Evidence must match the same source revision and tested binaries. Windows x64 requires MSVC. Linux and macOS require x64 and arm64 each. Each platform supplies report.json, inventory.json, tests.xml, consumer.json and soak.json. At least one passing platform supplies cutover.json. The checker also requires bindings.json and the grid directory. Missing or skipped runs, mismatched receipts or binaries and outstanding reviews block a switch. The check evaluates local evidence without inferring issue status from the network.

The [register](guarantees.json) separates 41 core guarantees from one SDK guarantee. It records Rust baseline `22289a1c` and partial historical coverage. [All three C++ behaviors are approved](https://github.com/arcships/rutis/issues/1537#issuecomment-8295498642). Failed application retains the old live instance and state. Failed reload keeps the last working module. A dev apply error keeps the old row running. Products that need to stop on failure must examine last_reload and stop or isolate explicitly. Process liveness alone cannot detect that condition. The rows are loader/apply-failure-rolls-back, loader/reload-all-or-nothing and host/dev-failed-reload-keeps-old.

Read `last_reload` for the most recent unresolved error. When several modules or the configuration fail, `reload_failures` lists the unresolved attempts in chronological order. Repairing one file keeps the diagnostics for other modules still serving old code. Inspect `active_versions` and the row's `generation` to identify the live version. A rejected source edit stays on disk. Repair or revert it before a cold start. Products that require a stop on failure should stop routing calls on detection and resume once the active version is verified and the diagnostic clears.

While the [review file](../cpp/release-review.json) has open items, differences lack approval or evidence is incomplete, the checker prints `BLOCKED C++ default switch` followed by reasons and exits 1. A clean check only admits a human decision. Review distribution and rollback under [#1475](https://github.com/arcships/rutis/issues/1475), regressions under [#183](https://github.com/arcships/rutis/issues/183) and role-level experience under [#663](https://github.com/arcships/rutis/issues/663). Switch the single default entry point after approval.

### Distribution and downstream checks

**Release maintainers** download five `cpp-evidence-*` artifacts, four `unix-*` artifacts and `dim-switch` from the manual run. Unpack each under `review/<original artifact name>/` and check out the same commit before running this command.

```sh
python -B cpp/release_check.py review/*/cpp-evidence --delivery review --report switch-review.json
```

Without a delivery directory the report includes `portable GNU/musl builds and live Dim switch`. The native Ubuntu builds serve as regression controls. Separate Linux builds target glibc 2.17 on x64, glibc 2.28 on ARM64 and musllinux 1.2 on both. Packaging checks ELF dependencies, search paths and symbol versions. Use the matching set for the destination, with separate musl package names and npm libc constraints. Fresh Debian and Alpine containers exercise these offline. Both macOS builds allow only system libraries and reject added runtime search paths. Unix distribution builds statically link OpenSSL from a digest-checked source archive. OpenSSL updates require rebuilding. Deployments still supply trusted CAs. Linux also links the GCC and C++ runtimes statically.

**Application maintainers** obtain the library, header, interface manifest and notices from `embedding.tar.gz`. Compare `distribution.json` with the consumer records. Each target retains `channels.json`, `packages/` and `wheels/`. The archive, npm and pip installations each call a Python plugin for 42 offline. Local RC1 and RC2 packages exercise upgrades with the same tested host, uninstall and project preservation. A mismatched digest stops packaging. These temporary versions and previews have no release signature or publication.

**Dim maintainers** inspect `dim.json` for the [pinned revision](https://github.com/arcships/dim/tree/f6ea5e1414ecf4941f20fdfa0c94aaed5b912035). The drill adds one test in a disposable checkout and restores the source after compilation. A real App Server uses a test model and SQLite. A Python tool in one session invokes the Dim TypeScript OCR descriptor and Go terminal drain through the external host. A separate working copy updates the host dependency lock and runs offline `npm ci`, then restores the old lock and reinstalls from it. The phases cover 0.26.0, the Linux x64 GNU candidate, restoration after rejecting a missing module and a cold start of the restored host. All four results must reach the same timeline. The database must pass its integrity check, locks, generated types and configuration must stay unchanged and the candidate digest must match the distribution. The switch covers the external host. The App Server retains its internal Rust runtime. Model inference and mobile devices are outside this drill.

Review links must identify comments in this repository. The offline checker verifies syntax only. Reviewers verify authorship, content and candidate revision.
