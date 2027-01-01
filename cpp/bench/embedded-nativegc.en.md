# Native cross-runtime GC in Rutis

[中文](embedded-nativegc.md) · [Host guide](../embedded.en.md) · [Engine patches](../archive/original/embedded/native/inject.py)

> Historical experiment. To replay these steps, [restore the snapshot](../archive/README.en.md). See the [current scope](../../docs/design-cpp-transition-2026-12-31.en.md) for the maintained features.

This Windows x64 experiment uses CPython 3.14.10 and Microsoft libnode 26.15.0 in Rutis. It preserves identity and write-through behavior on ordinary `rutis.call` paths. Plugins do not need to register references or enable debugging.

## Collection contract

* [Node-API](../archive/original/embedded/native/rutis-node.inc) labels only the host handles in this trial. It keeps roots strong and temporarily protects the watched native externals. [V8](../archive/original/embedded/native/rutis-remark.inc) defers those labels during a major collection, records reachability after ordinary and ephemeron marking, then marks all deferred handles before weak processing. The sampling code does not call the host during marking. Node builds with `--without-inspector`. The regression checks that `process.features.inspector` is false. Upstream V8 still generates internal protocol code. Rutis uses no inspector session, heap snapshot, closure enumeration or property heuristics.
* [CPython](../archive/original/embedded/native/rutis-python.inc) uses traversal slots and its cycle detector while holding the interpreter lock. It subtracts one trial reference per host root. It restores the generation lists and flags without changing real reference counts. Every reference to a capsule must come from unreachable containers before its edge can be cut. Frozen generations, exhausted budgets and unaccounted holders defer reclamation.
* [Rutis](../embedded/views.cpp) initially selects 512 roots per owner. Objects outside the page and in-flight arguments remain roots. Further C++ owners promote targets to external roots on subsequent passes. Only promoted IDs survive a yield. Before committing, the coordinator revalidates revisions and handle counts. Retiring generations try a direct neighbour first and can fall back to their full strongly connected component. Each lane releases its own handles and processes weak references before accepting new work.
* Work is incremental across bridge pages and propagation steps. V8 finishes any previous incremental marking and takes a synchronous major sample. CPython finishes a page under the lock with a limit of 65,536 objects and 262,144 visits. V8 accepts up to 131,072 selected and watched handles. Large graphs can remain retained. There is no hard pause bound.

## Safety checks

[The regression](../archive/original/tests/embedded_hidden.py) holds a JS → Python → JS cycle in a dependency's private field. After 700 ms, the previous host reported `Error: collected graph target`. The new tests use this topology and three JS environments. They cover private fields, a WeakMap with a live key, a closure, a Promise and a [native napi_ref](../archive/original/tests/embedded_pin.cpp). Each case builds 32 rings, reads and mutates the surviving ring twice and checks that all rings disappear after release. The WeakMap case drops the key while retaining the table.

[The CPython probe](../archive/original/tests/embedded_python_gc.cpp) alternates 1,000 times between retaining and releasing an external reference in functools.partial. It also checks frozen generations, budget exhaustion, finalizers, weak references and subsequent collection. The integration tests cover C++ handles across three retired heaps after shutdown, failed upgrades, overflow, concurrent writes and mutation after reload. Only trusted extensions that follow engine reference protocols are supported. Arbitrary background threads, unregistered pointers and every possible resurrection pattern remain outside this evidence.

## Pauses and resources

The hosts used identical scripts and package roots on one Windows x64 machine. They loaded humanize 4.12.1, semver 7.7.2, crc32c 2.9.post0 and @node-rs/crc32 1.10.6. Pillow 12.1.1 exercised expected rejection in a subinterpreter. The previous host used prebuilt engines. This build used clang-cl /O1, small-icu, disabled Temporal and OpenSSL without assembly. Build differences and system load can affect the results.

Six topologies of three to five heaps each built 96 rings. Times are milliseconds. The joint interval includes rendezvous and commit. Local GC callbacks measure each engine separately. Reclamation can overlap other lanes. Timings do not add up to a global pause.

| Metric | Previous | Native |
|---|---:|---:|
| Joint p95 / max | 1.810 / 1.893 | 0.615 / 1.552 |
| V8 GC p95 / max | 9.384 / 31.407 | 3.516 / 4.657 |
| CPython GC p95 / max | 5.182 / 8.165 | 2.253 / 4.862 |
| V8 GC events / total time | 158 / 621.37 | 271 / 445.42 |
| Joint events / total time | 29 / 14.12 | 89 / 24.74 |
| Total build time / host CPU delta | 489.29 / 3000 | 376.25 / 2625 |
| Median time from last release to observed zero | 324.08 | 407.44 |
| Maximum peak working set in MiB | 98.81 | 96.23 |

All six topologies also reached zero with 256 rings each. Nine additional process launches built 64 rings apiece. Polling at 100 ms or longer includes scheduling and retries. Local drain p95 was 6.266 ms in the 96-ring native run. Individual joint intervals fell while their count increased. Final reclamation could take longer.

| Native workload | Joint p95 | V8 GC p95 | CPython GC p95 | Local drain p95 |
|---|---:|---:|---:|---:|
| 256 rings per topology | 1.475 | 3.716 | 2.505 | 6.051 |
| Concurrent writers | 0.229 | 4.720 | 3.226 | — |
| Reloads | 0.582 | 4.650 | 3.047 | 8.374 |
| 10,000 rings per direction | 4.293 | 10.949 | 10.704 | 22.507 |

* Building 10,000 rings took 8.47 s from Python and 8.10 s from JS. Host CPU deltas were 5.28 and 4.77 s. Two rooted rings remained after 1.60 and 1.65 s, then one and finally zero. Sampled working sets started at 61.09 and 62.10 MiB, peaked at 98.65 and 103.82 MiB, and ended at 67.89 and 66.98 MiB. Maxima were 5.146 ms joint, 13.768 ms V8, 23.461 ms CPython and 26.777 ms for local draining.
* Writers completed 320,000 atomic increments with at least 193 ms of overlap in all 16 pairs. Two upgrades overlapped the writes by 164 and 255 ms. Peak working sets reached 97.54 and 104.04 MiB.
* Fifty single-service reloads per language took a median of 107.09 ms for Python and 139.92 ms for JS, with p95 of 128.15 and 167.77 ms. Peak working sets were 87.66 and 77.45 MiB. Both runs returned to 15 threads. Final working sets were 11.81 and 4.70 MiB above their starting points.

## Ordinary calls

Three alternating launch rounds recorded 19,200 in-process samples including package work and excluding input setup and stdio. Each cell gives p50 / p95 in microseconds. Results varied by direction and workload.

| Direction · small record or array length | Previous | Native |
|---|---:|---:|
| Python → JS · small | 46.10 / 114.40 | 42.60 / 122.50 |
| Python → JS · 256 | 101.60 / 208.80 | 86.70 / 222.80 |
| Python → JS · 1024 | 205.70 / 432.60 | 261.85 / 496.50 |
| JS → Python · small | 53.00 / 166.10 | 68.55 / 196.10 |
| JS → Python · 256 | 70.50 / 175.30 | 89.30 / 235.80 |
| JS → Python · 1024 | 135.30 / 274.10 | 114.00 / 272.00 |

## Reproduction

Use PowerShell 7 in the repository root. The [build script](../archive/original/embedded/native/build.ps1) checks archive hashes and applies the patches inside the work directory. It needs VS 2022 C++ Build Tools with the Windows SDK, CPython 3.14.10 x64, Node 24+, npm, CMake, Ninja, MSYS2 UCRT64, curl and tar. The first build compiles V8. On smaller machines run the engine script first with `-Jobs 3`.

```powershell
./cpp/embedded/verify.ps1
$work = "target/embedded-runtime"
$exe = "$work/build/cpp/embedded/rutis-embedded-host.exe"
$env:PATH = "C:/msys64/ucrt64/bin;" + $env:PATH
python -B cpp/bench/embedded_gc.py $exe "$work/packages" "$work/gc-run"
python -B cpp/bench/embedded_adaptive.py $exe "$work/packages" "$work/calls.json" --focus --long-dense --only-auto --launches 3
```

A second host build reused the engines in an empty build directory. A Windows junction to packages elsewhere triggered `Error: dependency outside package root: semver` in the demo. With a local copy in the actual package directory the demo returned `7,500` and both languages reported the same PID.

Use a new benchmark directory each time. Supply a previous instrumented host with `--timed-before` for comparisons. `RUTIS_GC_LOG` records per-thread events. Link the host with the patched python314.lib alone to keep a single DLL import table. Deploy matching engine binaries together.
