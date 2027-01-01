# Choosing a core and defining reload for the C++ host

[中文](design-cpp-core-2026-12-30.md)

> Historical baseline. See the [current scope and acceptance tests](design-cpp-transition-2026-12-31.en.md) before using these results.

**Status**　Draft, prototype implemented, 2026-12-30. **Issue**　[#1522](https://github.com/arcships/rutis/issues/1522), supported by #1523, #1524 and #1525 in [PR #1526](https://github.com/arcships/rutis/pull/1526).

## Decision

Keep an independent C++ Core in the experiment. The host, compiler and SDK are replaceable. Keep the Rust core as the sole lifecycle implementation in releases under [design principle §7](design-philosophy.en.md). **Do not ship two production cores.**

An application can embed a static library without building Rust and coordinate the final native write, snapshot handoff and image retirement in the same process. Existing `rutis-ffi` / `rutis-ops` already cover startup, service calls and config reload. Prefer them when those operations suffice. Today they expose no equivalent of the `NativeModule` candidate lifecycle, per-instance snapshot or precommit callback to a C++ caller. Extending FFI remains viable. Compiling a plugin with FTLC alone does not require changing cores. Embedding does not require FTLC, preemption or automatic object graph migration.

## What developers see

### Plugin authors

The [working project](../cpp/examples/modules/rutis.json) combines Python [welcome](../cpp/examples/modules/welcome.py) with C++ [counter](../cpp/examples/modules/counter/plugin.cpp) and [audit](../cpp/examples/modules/audit/plugin.cpp). From a project copy, `rutis-host invoke welcome.read '[]'` prints `1`. In one running host, keep the signature of `counter.next` and copy [v2](../cpp/examples/modules/updates/counter-v2.cpp) over `counter/plugin.cpp`. Starting from zero with two writes committed, v2 reads `ctx.previous_version()` and stages its conversion with `ctx.save(record)`. Calling `counter.details` returns `{"count":2,"label":"requests"}`. Declare services, read old versions and reject migrations in ordinary source.

### Assemblers and agents

Start `rutis-host run --stdio --wait-ready` and wait for the first success. The following console exchanges show separate invalid edits. Restore an array and assign unique row IDs before retrying.

```text
{"op":"reload"}
rutis> {"error":"rows must be an array","ok":false}
{"op":"reload"}
rutis> {"error":"duplicate row: counter","ok":false}
```

The first failure applies to the config, the second to `counter`. Send `{"op":"inspect"}` to read `graph.welcome.bindings.counter.owner`, row `generation` and `modules.counter.backend`. Verify with `{"op":"call","target":"welcome.read"}`. The control channel reports runtime facts. Edit source with any editor.

### Host owners

New bindings are visible when `Host::load(file, {"counter"})` succeeds. Inspect the exception's `what()` on failure. Stdio puts the same text in `error` without a separate numeric code.

| Condition | Exact message | Recovery |
| --- | --- | --- |
| counter still has a writer | `counter: state busy, retry reload` | Wait for the old work to finish, then retry with a fresh snapshot. Dev mode backs off and retries |
| The candidate rejects its staged value | `counter: migration rejected` | Fix the converter and resubmit. Old state and bindings stay available |

The [reload regression](../cpp/tests/modules.py) pauses `counter.next` before its first write and requests an upgrade. The old request commits 1 on release. After intentional rejection Python still reads 2. The fix rebuilds counter and welcome while retaining audit. The successful run prints this line.

```text
PASS busy counter, rejection, retry, count=3 audit=3, restart count=0
```

### Deployers

Ship [prebuilt Rust packages](../cpp/rust.en.md) per target. A fresh process returns `0` from `reader.read`. With `rust-native:other` configured, `rutis-host invoke other.pid '[]'` exits 1 in both cases below. Install the matching artifact for the first error. For the second, the author must export the entry with the matching SDK.

```text
rutis-host: missing native Rust plugin: other, run build or install
rutis-host: missing rutis_native_v1
```

## Dependencies and runtime rules

| Direction | Minimum surface and ownership |
| --- | --- |
| Application → [Host](../cpp/include/rutis/host.hpp) → [Core](../cpp/include/rutis/core.hpp) | The application owns Host and drives `load / poll / call_async / inspect / shutdown`. Another thread may call `request_stop`. Host resolves config, paths, sessions and nodes. A Core-only embedder supplies Plugins and uses `reconcile_transactional / poll / call_async / inspect / request_stop` |
| Host → [RuntimeRegistry](../cpp/include/rutis/runtime.hpp) → adapters | Register a prefix with `add`. Return process commands or `instantiate` in RuntimePlan. A native module supplies declarations, apply, state version and backend. Add package sources to the installer and compilers to the module loader |
| Plugin → Context → services | Depend only on service names and methods. The owner serializes graph commits. Workers can run different instances concurrently. Each instance has one writer. Avoid synchronous calls back into a waiting runtime. Cancellation is cooperative. A timeout cannot prove native code stopped |

1. Core derives the affected closure from declarations, bindings and the requested refresh set. The ordinary source path replaces a module even for body edits. Contract changes require rechecking dependents. Function replacement is limited to the experimental compiler's supported subset.
2. Within a state family, wait for old work and queues to drain before handing off. Instances own separate committed values. Candidates read an explicit versioned snapshot. Publish new bindings on success and discard rejected candidates. Events, network requests and external writes already issued cannot be undone. Never retain borrowed frames, pointers or callbacks beyond their lifetime. Release an image after the final closure owning its code has been cleaned up.
3. The installer takes a local edit lock, verifies cold start and waits for participating hosts. Atomic replacement of `rutis.lock` determines recovery after interruption. This protects packages, manifests, config and lockfile. Persist application data separately for restarts. Atomic replacement requires one filesystem. There is no distributed commit.
4. Both Rust modes use target-specific artifacts. Only trusted `rust-native:` code uses the versioned C frame and explicit value snapshots. Caught panics discard staged writes. Authors must retire threads, callbacks, thread-local destructors and external resources. Isolate crashes, aborts and non-returning calls in processes. Remote adapters support service calls and withdrawal on disconnect. Do not assume shared pointers, cross-node snapshots or exactly-once delivery.

## Same-input measurements

Each cell gives elapsed ms / sampled peak process-tree MiB. One build per path. Runtime columns use median time and highest sampled memory from three rounds in rotating order. First starts took 2414.5, 2281.5 and 1953.4 ms respectively. The medians do not bound first startup.

| Path | Clean build | Rebuild after one core diagnostic edit | Prebuilt start to verification | Python edit to verification | Restart to verification |
| --- | ---: | ---: | ---: | ---: | ---: |
| Rust FFI | 64094.0 / 2752.7 | 7832.9 / 2727.9 | 464.5 / 76.0 | 30.2 / 76.8 | 343.0 / 78.8 |
| CMake + GCC | 14297.6 / 1653.8 | 5687.8 / 490.7 | 253.9 / 64.4 | 251.7 / 93.6 | 255.4 / 66.1 |
| FTLC | 6669.4 / 1721.1 | 2800.9 / 1686.5 | 282.2 / 63.3 | 252.3 / 90.9 | 254.2 / 62.3 |

[Raw data](../cpp/bench/core-comparison.windows.json) from `8758352b` on Windows 11 x64, Core Ultra X7 358H, Python 3.14.10 and psutil 7.2.2. From the repo root use a clean Git index, local Cargo cache, Rust 1.100.1, CMake 4.4.4, Ninja, MinGW GCC 16.2, OpenSSL and [FTLC 0.4.27 with matching source](../cpp/README.en.md). Set `OPENSSL_ROOT_DIR`, `FTLC` and `FTLC_SOURCE`. Use a new output directory.

```powershell
python -B cpp/bench/core_compare.py target/core-run
python -B cpp/bench/host_compare.py target/core-run
```

Four build jobs produced a Cargo dev DLL, CMake Debug host and FTLC -O0 host. CMake configuration took an additional 1291.6 ms. Edits include compile and link. Ordinary FTLC recompiles the host. The runtime test removes compilers from PATH, embeds Rust via Python FFI and runs C++ as a stdio child. Samples roughly every 10 ms include the driver and Python workers and may double-count shared pages. Tools, debug information and process topologies differ. These figures characterize the tested workflows.

All paths read 1 through welcome. A pending request returned 42 across an invalid config rejection and the old service read 2. For the integer-to-record edit the harness explicitly seeded 2 with no concurrent writer. Read and audit both reached 3. Restart restored the configured 2, then read 3 with audit 1. The separate writer test above exercises native snapshot handoff. Rust FFI accepted identical duplicate rows. C++ rejected them. C++ built the core faster but used an extra process during the Python swap and took longer to verify. Neither complete compatibility nor a general speedup follows.

## Compatibility and acceptance

Released artifacts, protocols and persistence formats are unchanged. Existing users have no migration. Rebuild legacy Rust host libraries with the new SDK. Reject wrong targets, entry points, module names and unknown state versions. Platform evidence applies only to tested targets.

- #1522 uses this comparison, the [guarantee index](../cpp/bench/guarantees.en.md) and an [independent embedder](../cpp/examples/extension/main.cpp). A new shared guarantee needs a common regression or a documented difference. Before replacing the released core, resolve differences or approve explicit compatibility changes and revise the design principle.
- #1523 uses the [clean FTLC build and unpack test](../cpp/reproduce_ftlc.py). Specialized front ends, scheduling and automatic migration experiments stay outside the public contract.
- #1524 [fault injection](../cpp/tests/upgrade.py) checks on-disk recovery with multiple hosts, cold starts, rejection, timeout and interrupted commit.
- #1525 [mixed Rust modes](../cpp/tests/rust_mixed.py) checks host and child PIDs, repeated swaps, tenant isolation, mappings and temporary file retirement. Both sides check frame layout and operation numbers independently.
