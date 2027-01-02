# Ten million records, a million weak targets and GC pauses

[中文](embedded-weak.md) · [Build](../embedded.en.md) · [Previous measurements](embedded-drain.en.md)

> Historical experiment. To replay these steps, [restore the snapshot](../archive/README.en.md). See the [current scope](../../docs/design-cpp-transition-2026-12-31.en.md) for the maintained features.

**The runs exceeded the 10 ms target.** Each runtime held 10M records, 1M weak targets and 1M additional subgraphs with back edges. The longest timed events in the three new runs were 21.40, 23.18 and 22.12 ms. The previous build recorded 620.31, 666.04 and 654.72 ms under the same workload. There is no hard real-time guarantee for callbacks, engine safepoints or service latency.

## Workload and measurement

Windows x64, Intel Core Ultra X7 358H with 16 logical processors, Release builds. Both hosts use custom CPython 3.14.10 and Microsoft libnode 26.15.0 binaries. V3 is the [previous delivery](embedded-drain.en.md) and V4 contains these changes. The main test alternates V4 then V3 across three pairs of fresh processes. Each graph has one cross-runtime cycle. Python adds a million empty sets as weak targets. JS registers a WeakRef and a FinalizationRegistry entry for every tenth record. Each side adds one subgraph with shared children and a cycle per ten records. A single giant strongly connected component and ten million cross-runtime edges were outside this workload.

The [plugins](../archive/original/tests/embedded_drain.py) use humanize 4.12.1 and crc32c 2.9.post0 from PyPI and semver 7.7.2 and @node-rs/crc32 1.10.6 from npm for formatting, version parsing and CRC checks. Plugin code creates the graph. During marking the test moves a proxy and throws. After removing the Python root it checks identity and weak targets through a hidden JS closure. It drops the closure, invokes CRC during disposal, rejects a broken reload, checks the old service and then installs a valid update. Each heap received exactly 1,000,000 callbacks with no early or duplicate notifications and no surviving weak targets.

Each column is the median of three runs. For maximum values we first take the largest event within each run. Times are ms unless indicated. Timers overlap across host and engine. The maximum is the longest timed event in the native log including GC during construction, trials, joint commit, disconnection, disposal, callbacks and reload. A busy owner does not imply a whole-process pause. The maximum excludes uninstrumented queueing and does not represent end-to-end latency or total collection duration. Every trace was checked for dropped samples.

|  | V3 | V4 |
|---|---:|---:|
| Longest timed event | 654.72 | 22.12 |
| Maximum V8 trial | 28.06 | 10.18 |
| Maximum Python trial | 3.28 | 0.31 |
| Maximum joint commit | 0.056 | 0.073 |
| Maximum drain including synchronous work | 69.25 | 21.94 |
| Maximum V8 GC across run | 38.31 | 21.66 |
| Maximum CPython GC across run | 654.71 | 4.19 |
| Maximum Python disposal batch | 9.25 | 9.21 |
| Maximum V8 callback turn | 16.47 | 21.43 |
| Record construction | 4,497 | 3,883 |
| Last root to both drains | 1,586 | 920 |
| Last root through cleanup | 3,502 | 2,821 |
| CPU through cleanup | 5,719 | 5,484 |
| Peak working set in MiB | 3,190.9 | 3,145.9 |
| Working set after cleanup in MiB | 641.2 | 660.3 |
| Private memory after cleanup in MiB | 653.3 | 672.4 |
| Working set after reload in MiB | 166.5 | 182.6 |
| Host threads while holding graph | 15 | 19 |

From removal of the last root through the end of the trace, the three runs recorded 8, 6 and 8 events above 10 ms, including overlapping events. Across the three runs, the largest V8 GC was 23.04 ms and the largest CPython GC was 4.20 ms. The worst V8 callback turn took 23.18 ms. The largest V8 trial was 14.85 ms. Each run released Python storage in 16,602 batches with a worst per-run P99 of 0.228 ms and a maximum of 9.33 ms. The 7,813 follow-up V8 cleanup turns per run had a worst P99 of 0.248 ms. CPU is summed across host threads. Completion includes polling at about 30 ms intervals, CRC calls and empty queues. Weak handles and callback records remain resident. V4 saved about 45 MiB at peak but retained about 19 MiB more at completion.

### Why the runs exceeded 10 ms

- Clearing in the major V8 collection at disconnection took 12.69, 13.00 and 13.31 ms. This phase covers other engine clearing work as well. Confirmation, marking, sweeping and evacuation cost additional time.
- Default callbacks write indices into sets and can trigger GC. One separate run used preallocated byte tables with duplicate detection. The largest JS callback turn dropped to 0.282 ms, while disconnection took 25.42 ms. Engine clearing used 15.76 ms and sweeping plus evacuation and finishing used about 8.71 ms. The engine alone can exceed the target.
- One run per build removed extra nested subgraphs while keeping 10M records and 1M weak targets per heap. The maximum fell from 95.97 to 24.51 ms. Completion took 2.17 s on V3 and 2.27 s on V4. CPU increased from 4.06 to 4.63 s. Graph shape affects throughput.

## Engine and host changes

1. [V8 trials](../archive/original/embedded/native/rutis-trial.inc) sweep remaining old pages in small batches and revisit roots following concurrent convergence. Resolvable WeakMap edges are processed early. Watches already reachable from independent roots before conservative seeding do not require an exact retry. After an exact negative trial the [owner](../embedded/node.cpp) can stage the next major mark before cross-heap commit. Handles remain strong. Cancellation restores standard root scanning. V8 still confirms roots and the ephemeron fixed point at a safepoint.
2. [V8 clearing](../archive/original/embedded/native/rutis-parallel.inc) checks and clears dead targets in parallel at a safepoint. Unregister token tables still require serialized updates. [Pending registrations](../archive/original/embedded/native/rutis-retire.inc) remain on the traced active list. The owner visits up to 1,024 entries and transfers at most 128 per normal step. A weak global follows evacuation. Unregister or new deaths can invalidate the cursor. Pending registrations can still be cancelled. Failure to allocate a cursor can lead to synchronous scanning. The registry and observable target pointers have separate lifetimes.
3. [CPython](../archive/original/embedded/native/rutis-python.inc) recognizes closed subgraphs of exact lists, dictionaries and tuples beneath large lists. Each group is limited to 32 containers and 128 visits. The engine counts every local reference and rechecks ownership before breaking cycles. Acquiring a new strong reference prevents clearing. Spent exact weak references leave the cyclic tracker once both target and callback have been cleared. Peeling sinks from remaining graphs of at most 64 nodes distinguishes shared children from cycles. Each main run dismantled one million closed subgraphs without a residual full-heap scan.
4. The previous limits still apply to large lists. Plans cover up to 32 exact lists of at least 4,096 entries, with at most 256 urgent slots per list. Large connected components, open subgraphs, watched dictionaries, custom destructors and native extensions may still need synchronous processing. A callback can block indefinitely. V4 caps V8 semi-spaces at 2 MiB and uses eight platform workers. The measurements include both changes.

## Ordinary calls

Three alternating launches per case yielded 57,600 samples. Values are P50 / P95 in microseconds. Small objects and dense traversal show mixed changes. Median peak host working set was 63.12 MiB for V3 and 64.05 MiB for V4.

|  | Object or length | V3 | V4 |
|---|---|---:|---:|
| Python → JS | Small | 27.7 / 66.6 | 23.2 / 58.3 |
| Python → JS | 256 | 51.3 / 107.2 | 47.95 / 104.4 |
| Python → JS | 1,024 | 122.75 / 245.9 | 125.5 / 244.7 |
| JS → Python | Small | 35.8 / 97.1 | 36.1 / 83.8 |
| JS → Python | 256 | 38.2 / 98.8 | 36.9 / 98.1 |
| JS → Python | 1,024 | 44.8 / 112.1 | 40.5 / 98.2 |

## Reproduction and regression tests

Follow the [build requirements](../embedded.en.md) and run these commands from the repository root. Rebuild both engines even for an existing V3 directory. Omit `--complex` for flat records. For V3, use the corresponding executable and omit `--require-v4`. Timed CSV events use nanoseconds. Entries starting with `@` hold counters or diagnostics. The `-us` suffix indicates microseconds.

```powershell
./cpp/embedded/verify.ps1
$d = Resolve-Path target/embedded-runtime
$exe = "$d/build/cpp/embedded/rutis-embedded-host.exe"
$env:RUTIS_PYTHON_HOME = python -c "import sys; print(sys.base_prefix)"
$env:Path = "$env:RUTIS_PYTHON_HOME;C:/msys64/ucrt64/bin;$env:Path"
python -B cpp/tests/embedded_drain.py $exe "$d/packages" "$d/weak-10m.json" --count 10000000 --weak 1000000 --complex --require-v4
```

The first CTest run alongside the stress test passed 32/33. The hidden-root case timed out on the call loading `pin.node`, then timed out waiting for the host to exit. With the original timeouts, three standalone repetitions passed and the full rerun passed 33/33. The cause of the timeout remains unknown.

The V8 test covers reacquisition after staging, unregister between rounds, removal of the current cursor, another major collection and 32,768 valid callbacks. CPython tests cover cancellation, freeze, external roots, 8,192 weak callbacks and 4,096 closed subgraphs, including a reference reacquired before disposal. Additional runs covered three and four heaps, concurrent writers, 10,000 cycles per direction and 50 reloads per language. The stress suite ran alongside CTest for correctness. Observed cumulative CPU for six 96-cycle shapes increased from 1.19 s to 2.63 s in that run. It does not establish a steady-state throughput ratio. Replaying injection on files from original archives twice reproduced all 14 Node/V8 and four CPython source files byte for byte.
