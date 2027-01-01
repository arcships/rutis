# Rutis C++ architecture audit and feature inventory

[中文](architecture-audit.md) · [Build](../README.en.md) · [Core decision](../../docs/design-cpp-core-2026-12-30.en.md) · [Guarantee index](guarantees.en.md)

> This audit describes the starting point. See the [implementation and release criteria](../../docs/design-cpp-transition-2026-12-31.en.md) for the results.

**Keep the C++ implementation, extract a standalone Core first and defer the production switch.** The valuable property is one lifecycle for local plugins, external processes and remote services. Compilers, language engines and networking can vary independently. Start by changing build targets and dependency direction.

This review covers `experiment/cpp-host` at `b8f93c8f` plus local uncommitted work, including embedded engine experiment V7. Before this report, Git saw 323 files in `cpp/`. Compared with the working copy of `chore/unused-dependencies` at `24855b06`, 173 match after line ending normalization, 50 differ and 100 exist only in the experiment. The latter include the FTLC lock and reproduction scripts, upgrade coordination and embedded engines. Preserve the newer changes when reconciling the copies. This audit leaves the trees separate and runtime behavior unchanged.

[Design principle §7](../../docs/design-philosophy.en.md) requires a single lifecycle implementation, currently Rust in releases. “Standard” below refers to the proposed responsibilities of the C++ candidate. Keep the released implementation until an explicit decision updates this rule and an operational rollback is tested. Rust plugin support is independent. This review excludes the Rutis CLI product, Agent, DSH and aimux-llm business logic.

## 1. Product boundaries

1. **Standard delivery** defines stable behavior across plugins. Core manages lifetimes and calls. Host adds projects, sessions and operational controls. SDKs and package tooling can ship independently and stay out of the running process.
2. **Optional extensions** carry extra dependencies, memory, platform constraints or trust requirements. Disabling a feature should eliminate its toolchain, libraries and headers from the minimal build. Keep explicit support and retirement criteria for experimental adapters.
3. **Retire from active maintenance** means excluding the feature from production builds, public contracts and mandatory validation. Preserve a pinned snapshot, reproducible inputs and negative regressions before removal. No code is deleted here.

### Standard delivery

| Component | Keep | Maintenance boundary |
|---|---|---|
| [Core / Context](../include/rutis/core.hpp) | Required and optional services, injection, scopes, generations, invalidation, dependency-ordered teardown and retry | One lifecycle owner. Service contracts describe names and sync or async methods. Languages, paths and addresses belong outside |
| [Execution and resources](../src/native.cpp) | Serialized writes per generation, concurrency across instances, asynchronous results, cancellation, timers, cleanup and diagnostics | Keep the ordinary executor and injection interface. Bound queues, specify deadline outcomes and use processes where termination is necessary |
| [Values and references](../include/rutis/value.hpp) | Portable data, encoding, bytes with explicit length and standard errors. Sessions own reference grants and release | Keep typed representation. Negotiate types across processes and reject local pointers on the wire |
| [Projects and instances](../src/planner.cpp) | Preflight, declarations, dependency waiting, layers, instance trees, events, inspection and explicit persistence | Host presents desired state to Core. File changes, edits and manual reload should share preflight and commit |
| [Replacement](../src/core.cpp) | Check affected rows, drain old writers, stage a versioned snapshot and retain old instances on rejection | Snapshots live for the host session. Restart recovers disk versions. External writes, arbitrary pointers and cross-node actions have separate guarantees |
| [Local sessions](../src/session.cpp) | Protocol 5 handshake, framing, chunks, reference revocation, callbacks, synchronous wait checks, supervision and crash isolation | Ship process support with Host. Install language dependencies on demand. Process separation alone provides no permissions sandbox |
| [Extension interface](../include/rutis/extension.hpp) | `HostBuilder`, `Extension`, `RuntimeRegistry`, `RuntimePlan`, `Executor`, prelinked C++ Plugin | Reuse current registration points. Ship a source interface and keep FTLC scheduling macros out of the public Plugin layout |
| [SDK and delivery](../tools/rutis_dev) | Scaffolding, dependency resolution, lock and digest verification, frozen install, tests, offline bundles and recovery | Keep the tools separate. Preserve [upgrade coordination](../src/upgrade.hpp) and transaction callbacks. Recovery covers participating hosts on a local filesystem. Custom embedders must participate explicitly |
| [Developer feedback](../src/main.cpp) | `check`, `inspect`, `status`, explicit refresh sets, failures and verifiable calls | Keep the thin driver. Agents can work on ordinary source and query state. JSON for configuration and control does not require a JSON source editing language |

### Optional components

| Module | Recommendation | Conditions and cost |
|---|---|---|
| [Python, Node, Go and Rust process adapters](../src/runtime.cpp) | Distribute on demand. Prefer for third-party plugins | Manage child processes, serialization and versions. Bun and Swift have launch entries and need end-to-end evidence before support is promised |
| [Nodes and remote runtimes](../src/remote.cpp) | Retain with separate network and TLS dependencies | Preserve authentication, leases, heartbeat, reconnection and no replay. Verify takeover on real devices and compatibility with older peers beyond loopback tests |
| [C++ source modules](../src/module_engine.cpp) | Retain one module entry with two development backends | Platform compilers produce temporary libraries. In-memory FTLC supports a subset. Production may prelink. Current platform source packages still require a compiler |
| [FTLC development tools](../project) | Keep a pinned, separately built function-edit tool | Signature, header, template, static object and exception changes may fall back. Make the supported set explicit. Compile in a separate worker process or development host and revalidate the version at commit |
| [Precompiled Rust](../rust.en.md) | Keep process mode and trusted native adapters | End users need no Cargo. Only authors build Rust. Match platform and entry. Specify unloading, thread and callback lifetime rules. Native failure may terminate the host |
| [Standard CPython and libnode](../embedded.en.md) | Independent extension for trusted, frequent calls | Keep typed calls, batches, dependency directories and optional shared interpreters. Shared groups can share globals and blocking. Shared leaves currently cannot call out |
| [Borrowed buffers](embedded-native.en.md) | Keep a fast path with explicit owners | Fixed size, tracked generation, synchronized writes. Views can delay retirement. Copy or reject according to contract. Size must never change write semantics |
| [Live object views](../embedded/views.cpp) | Trusted local use under explicit contracts, outside stable API | Prefer ordinary value calls. Keep cycle rejection on standard engines. Expose references, retiring generations and retained bytes. Avoid assuming universal third-party object compatibility |

### Retire from active maintenance

| Experiment | Replacement |
|---|---|
| [Custom V8 and CPython GC](../archive/original/embedded/native) | Freeze the prototype and pressure cases. Exclude it from product builds. Final marking, weak slot journals, relocation and integer Set precommit depend on engine internals. Use standard engines, values and limited borrowing |
| [FTLC asynchronous preemption, stack migration and blocking prediction](../archive/original/preempt) | Remove from mandatory SDK release validation. Keep blocking regressions. Use cooperative cancellation and bounded executors for trusted code, processes for hard termination |
| Duplicated resident editors and an unrestricted hot patching promise | Archive the [fixed-file example](resident.en.md) as a product entry. Keep the compiler used by FTLC modules and the [project editor](buffers.en.md). Do not remove the entire resident directory |
| Automatic migration of arbitrary C++ pointer graphs, universally writable cross-language graphs and compiler inference of business edits | Drop these roadmap expectations. Preserve explicit versioned converters, narrow services and normal source edits. These ideas are not general capabilities of the standard host or counted as removable implementations |
| Two permanent production lifecycles and parity claims from test identifiers alone | Keep the Rust reference and shared inputs. Compare replies, states, teardown order and errors |

## 2. Findings

### Build boundaries

The current [CMake target](../CMakeLists.txt) puts 26 translation units into one static archive. The linker selects members by reference. Both programs below used the same default Release library and the same plugin. Both returned 42. GCC 16.2 compiled both drivers with C++20 and `-O2 -static -s`. Each ran ten times in alternating order on Windows x64. The table shows medians sampled about 80 ms after the reply.

| Consumer | Archive members used | Executable MiB | Working set MiB | Private commit MiB | Threads | Children |
|---|---:|---:|---:|---:|---:|---:|
| Core with a directly registered plugin | 5 | 1.585 | 5.82 | 1.02 | 4 | 0 |
| Host with empty configuration and the same plugin | 25 | 8.562 | 8.12 | 1.68 | 5 | 0 |

These snapshots after a call cannot establish peak usage or guaranteed savings. Host provides more functionality. File size and memory are separate. A second minimal static library compiled only `core.cpp`, `dependencies.cpp`, `native.cpp`, `value.cpp` and `json.cpp`, without linking OpenSSL. Call, value and lifecycle plus configuration tests passed 3/3. The last executable also compiled `config.cpp` for 105 schema cases.

| Finding | Cost | Change and acceptance |
|---|---|---|
| The [exported package](../cmake/rutisConfig.cmake.in) always finds OpenSSL. The default installation copies `embedded.hpp` without exporting its optional target | Consumers without networking must configure TLS. A visible header may have no implementation to link | Provide an independently installable Core. Require TLS only for nodes and keep `rutis::rutis` as a compatibility entry for the full Host. External Core consumers must build with OpenSSL disabled and receive only selected headers |
| [Host::Impl](../src/loader.hpp) holds the project, sessions, events, nodes and Core. Eight source files directly include this internal header | Even the local-only Host probe pulls in networking, compilation and Rust dynamic loading | Move [default registration](../src/runtime.cpp) to assembly, then separate nodes and sessions. Verify excluded modules disappear from link maps |
| [Core](../src/core.cpp), [sessions](../src/session.cpp) and [workers](../src/native.cpp) use different deadlines | Native synchronous calls default to one second. Ordinary sessions start with no explicit call limit. Native candidate transactions and validation each have a separate one-second deadline. Core drains for about 100 ms on shutdown. The CLI has an outer deadline | Propagate remaining time per operation. Distinguish unstarted, executing, cancelled and completed work. Never implicitly retry a non-idempotent call on timeout. Bound queues and signal overload |
| The ordinary pool defaults to at most 64 threads without an equivalent hard limit on queue admission. Uncooperative work can continue after shutdown | Other instances can wait when all lanes are blocked. Detachment cannot establish cleanup | Test pool saturation, late callbacks across generations, cleanup failures and restart. Use processes for plugins requiring hard termination |
| The [platform compiler](../src/portable_module.inc) waits synchronously for a child, indefinitely on Windows. The FTLC module compiler has a global lock | A stalled compiler can block the owner even with concurrent plugin callbacks | Build candidates outside the owner and commit with a version check. Test hung compilers, stale candidates, rejection and peer responsiveness |
| [Value](../include/rutis/value.hpp) exposes mutable buffers and Live. The [wire path](../src/references.cpp) rejects both directly | Local semantics reach the common API even when embedding is off | Keep view operations and lifetime in the extension. Use portable public values, specify sharing, copy and rejection, and test the same inputs across both boundaries |

### New tests and counterexamples

- Fresh default Release build and install, **21/21** CTest and **1/1** independently installed extension test. With OpenSSL discovery explicitly disabled, consumer configuration failed. The minimal build demonstrates this dependency can be separated.
- A separate build used unmodified GC in CPython 3.14.10 and Microsoft libnode 26.15.0 with existing local dependencies and no extra V8 BackingStore bridge. **2/2** tests passed. One process ran humanize 4.12.1 / 4.13.0 and semver 7.7.2 / 7.7.3, covering bidirectional calls, version isolation, failed updates preserving service and restart. The [standard build](../embedded/views.cpp) rejects closing a cross-heap cycle. Patched engine capabilities remain separate.
- Replayed the C++ side of 23 `check` inputs against archived Rust results from `22289a1c`. **Nine decisions differed**. C++ accepted `bad_observability`, `unknown_observability`, `bad_installed`, `bad_python_option`, `bad_go_idle`, `go_eager_idle` and `array_runtime` where Rust rejected them. The reverse applied to `duplicate` and `missing_id`. Choose rejection, compatibility or migration warnings per case.
- Repeated a Node to Python process call. Integer 17 and bytes `[97,98,99]` worked. Map and Set lacked negotiated support. Default CTest success does not establish parity. The [registry check](../tests/framework.py) matches identifiers and text anchors. Add executable paired assertions for the 42 entries.
- Rust, FTLC and custom engine forks were not rebuilt. This run did not retest macOS, Linux, physical remote devices or every language SDK. Issue numbers refer to the locally recorded scope of [#1528](https://github.com/arcships/rutis/issues/1528) and make no claim about current tracker status.

### Historical measurements behind the decisions

| Evidence | Architectural implication |
|---|---|
| [10,000 FTLC edits](buffers.en.md) across six selected functions had a median of 2.02 ms, maximum 7.11 ms and working set near 176 MiB. Forced flush peaked at 17.61 ms | Useful for agent iteration. Keep development tools off deployment hosts. The test excludes inference and does not establish arbitrary C++ editing or crash-atomic saves |
| [24 embedded services](embedded-opt.en.md) took 285.59 MiB in separate environments, 65.87 MiB shared by language, and 146.28 MiB with process adapters | Sharing leaves can save memory. Choose processes when isolation matters. Shared state and blocking affect different groups |
| [Blocking prediction](../archive/original/preempt/learning.en.md) saw about 90.43 ms for a peer's first response during the first unexpected wait versus about 0.035 ms with consistent isolation | Protect that first wait explicitly. A prediction cannot guarantee isolation |
| [Two heaps with ten million rows each](embedded-closure.en.md) completed 7/13 V7 attempts. Every completed run had a measured interval over 10 ms. Interrupted cleanup under saturation peaked at 68.64 ms with about 3,140 MiB peak working set on a diagnostic 15-second call deadline | The graph itself accounts for substantial memory. Retain failure fixtures. Exclude engine forks by default. Standard engines also have no hard real-time guarantee |

## What developers see

These are real outputs of the current implementation. Proposed split targets have not shipped.

**Plugin authors**　The test service has one method returning 42. Both direct embedding and full Host print the same line.

```text
42
```

**Project maintainers**　Running `rutis-host check rutis.json` on the duplicate row project and the missing ID project returns exit 1 each time.

```text
rutis-host: duplicate row: probe
rutis-host: missing field: id
```

**Host developers**　A native method waits for release. The caller times out, then the harness releases the method. The counter still advances. This controlled in-process write does not establish a new generation state commit. Elapsed times are from this run.

```text
caller=native call timed out elapsed_ms=1004 started=1 before_release=0
after_release=1
```

**Operators and integrators**　A subscriber failed before its provider restarted. A separate case delayed cleanup by 375 ms and sampled it at shutdown return and later. Selected output follows.

```text
restart_error= provider_running=true retry_running=false subscriber_starts=1 cleanups=1 provider_has_own_during_cleanup=false
shutdown_ms=109 done=false
error=delayed: native shutdown timed out
later_done=true
```

## 3. Suggested order

| Order | Scope | Evidence needed |
|---|---|---|
| 1. Separate builds | Minimal Core, standard Host, nodes, adapters, development and package tools | Independent consumers install Core alone, omit TLS without networking and run prelinked plugins without compilers or engines. Test minimal, process and standard embedded profiles separately. Split [FTLC host acceptance](../reproduce_ftlc.py) from scheduler research |
| 2. Reliability | Generations, retry, event order, shutdown, timeout and recovery, #1529–1533 and #1536–1539 | Pin counterexamples. Report real or indeterminate outcomes for late writes without replay. Assert service visibility and retry policy. Reject stale generation takeover after teardown, upgrade rejection or restart |
| 3. Protocol and projects | Config, values, devices, leases, transports, publication and old projects, #1534–1535, #1540, #1542–1545, #1548 | Tests and migration decisions for all nine differences. Map/Set round trips preserve key types and set semantics. Old peers reject explicitly. Repeat real device takeover, version skew, disconnect and project replay |
| 4. Supported products | SDKs, diagnostics, management, tooling and platforms, #1541, #1546–1547, #1549–1551 | Each supported language passes its own authoring, install, update and recovery tests. Publish limitations. Python or C++ edits trigger no Rust build. Handle the Rust baseline test separately |
| 5. One release core | #1552–1553 | Each stable guarantee has an executable comparison or an approved difference. Rehearse switching and restoring packages and state before deciding on replacement |

**Size method**　By directory and purpose, 234 source, build and patch files contain 37,482 nonblank lines including comments, tests and tools. The tests directory has 7,431 lines, preempt 5,508, embedded bridge 3,841, engine patches and build 2,505, project and resident together 3,381. The preempt directory includes fixtures and benchmarks. Counts cannot predict default process cost or safe deletion size. Upstream engine source is excluded.
