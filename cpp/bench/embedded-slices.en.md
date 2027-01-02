# Incremental cross-runtime GC and million-object tests

[中文](embedded-slices.md) · [Host](../embedded.en.md) · [Synchronous baseline](embedded-nativegc.en.md)

> Historical experiment. To replay these steps, [restore the snapshot](../archive/README.en.md). See the [current scope](../../docs/design-cpp-transition-2026-12-31.en.md) for the maintained features.

## Result and limits

One Python–JS cycle held a million children on each side. The old host still had two survivors at the last poll. Both weak probes were empty at the first poll after dropping the last root on the new host. Working set fell from 258.31 MiB after construction to 63.47 MiB. Peak working set rose from 267.90 to 312.06 MiB. This remains an experimental host for trusted packages. Use process isolation when hard pause limits matter.

- The [V8 patch](../archive/original/embedded/native/rutis-trial.inc) starts a native incremental major cycle with the existing write barriers, concurrent queues and epoch ID. Each advance targets 500 µs or 256 KiB. In this build the internal entry point `AdvanceForTesting` calls `Step` directly. Remove labels and temporary strong pins before returning. Let V8 finish abandoned epochs normally and reject obsolete IDs.
- Defer enrolled handles only in the initial major root scan and corresponding final remark. Reacquire slots at remark, finish the closure including ephemerons, conservative roots and embedder references, then sample and restore every deferred strong root before weak clearing. An uncertain fixed point retains objects. Explicit cleanup requests memory reduction and cancellation of concurrent optimization, which may affect JIT warm-up. Ordinary probes do not make this request.
- The [CPython patch](../archive/original/embedded/native/rutis-python.inc) counts internal edges in a separate table, seeds live roots from excess references, propagates liveness and counts bridge references from unreachable objects. It uses blocks and incremental bucket splitting. Each turn allows approximately 8,192 units of work, with resumable indices inside built-in lists, tuples, dictionaries and sets. Slices leave reference counts, generation links and collection flags intact. A single extension `tp_traverse` call is indivisible.
- The [host](../embedded/views.cpp) remembers object IDs and owner revisions. Idle turns resume traversal. Unchanged participants may reuse completed results. Plugin entry, unpins and reloads invalidate affected results. Borrowed Python pointers require exclusive access to the interpreter by the owner. Check thread generations on resume and commit. Frozen generations, additional threads and uncertain graphs retain objects. Cancellation frees only the side table. Continuous mutation can delay reclamation.
- The joint pause validates revisions, selected roots and C++ ownership before cutting edges. Retirement uses queue order. A retained generation yields its place. After cutting, each owner finishes local cleanup before the next job so that weak reads cannot see a disconnected proxy. This can still block during Python destruction and local collection. V8 remark, restoration of large deferred graphs and compaction also have no hard time bound.

## Packages and measurement

Windows x64 Release, patched CPython 3.14.10 and V8 from Node.js 26.15.0. Dependencies included unmodified humanize 4.12.1, semver 7.7.2, crc32c 2.9.post0 and @node-rs/crc32 1.10.6. The previous host kept its own matching DLLs. Some regression tests ran concurrently with GC stress, so scheduling noise is expected. Ordinary call comparisons ran separately with alternating launch order. Process CPU covers multiple threads. psutil sampled working set, peak and private bytes.

`RUTIS_GC_LOG` records per-thread events. Tables below use milliseconds and per-event percentiles. Engine callbacks include automatic GC and V8 incremental start notifications. Trial, native GC, joint and drain intervals can overlap. Do not add them. Observed release times include polling and stdio delay.

### One large native graph per heap

The [test](../archive/original/tests/embedded_slices.py) stores a JS proxy at the end of a Python list, moves it to the front after marking starts and throws. It checks identity, retention through a closure, dropping the last root, weak liveness and reload. One Python cancellation was recorded at the million-object size. Only the old host needed a manual edge cut after measurement for shutdown.

| Children per heap | Last old observation | First new observation | Peak MiB old / new | New MiB after release |
|---|---|---|---|---|
| 120,000 | alive at 3,558 ms | empty by 572 ms | 86.84 / 90.16 | 61.20 |
| 1,000,000 | alive at 3,590 ms | empty by 573 ms | 267.90 / 312.06 | 63.47 |

The old collector stopped at 65,536 objects or 262,144 edges. The new million-object run recorded 4,166 CPython slices, 35 V8 probe events and six joint checks. Process CPU deltas were 6,938 and 1,453 ms respectively. The observation windows differ, so this is not a speedup ratio.

| Phase at one million | New P95 | New max | Old max |
|---|---:|---:|---:|
| CPython probe | 1.572 | 3.529 | 2.118, aborted |
| V8 probe | 2.066 | 23.807 | 46.170 |
| Joint | 0.060 | 0.060 | 2.123 |
| V8 GC callback | 12.431 | 23.789 | 46.142 |
| CPython GC callback | 0.347 | 33.216 | 59.158 |
| Drain | 24.678 | 24.678 | no cut |

The longest Python GC occurred during construction before the first probe. The longest V8 probe included final remark. The old host still used 237.02 MiB at its last poll. A single working set sample cannot establish long-term leak freedom.

### Multiple runtimes, concurrent writes and reloads

Six topologies with three to five heaps and 96 rings per topology. Cells show P95 / maximum. A complete old trial and one new slice have different granularity.

| Phase | Synchronous | Incremental |
|---|---:|---:|
| V8 probe | 1.739 / 2.393 | 0.507 / 1.506 |
| CPython probe | 0.135 / 0.274 | 0.064 / 0.155 |
| Joint | 0.551 / 0.782 | 0.170 / 0.219 |
| V8 GC callback | 2.699 / 5.036 | 0.860 / 2.740 |
| CPython GC callback | 1.766 / 2.926 | 1.905 / 2.916 |
| Drain | 4.375 / 5.218 | 3.902 / 4.600 |

Summed CPU deltas fell from 2,063 to 1,281 ms. The highest peak working set rose from 96.10 to 100.13 MiB. Local CPython GC P95 increased. Additional tests covered 256 rings per topology, nine repeated runs and 10,000 independent cycles per direction. The latter kept two, one and finally zero external roots. Maximum joint time was 2.982 ms and maximum drain was 14.605 ms.

The two owner languages completed 320,000 concurrent atomic updates with exceptions and reloads. Each direction refreshed the source 50 times and both sides five more times. Source refresh P95 was 79.37 ms for Python and 94.75 ms for JS. Both started and ended with 15 threads and peaked at 16 sampled threads. Separate checks covered private fields, WeakMap, closures, promises, native addon retention, a C++ anchor across three heaps and eight directly interrupted V8 epochs. These tests cannot prove safety for every extension or schedule.

## Ordinary calls

The API remains `rutis.call`. Core still checks binding, cycles, cancellation and timeout. The common synchronous path can wait for completion before waking the caller, while still serving data requests. Validated dense small integers in V8 go directly to a revocable read window without a key list or intermediate typed array. Holes, accessors, non-enumerable properties and negative zero fall back to the previous checks. JS handles ordinary array indices in a separate fast path. The window copies integers and preserves object identity and write-through behavior.

Four alternating launches per case yielded 128,000 calls overall. Latency includes the real package logic and excludes setup and stdio. Cells show P50 / P95 in microseconds. All six medians decreased. P95 increased by 1.9 µs for 256 integers from Python to JS.

| Direction and input | Previous | Current |
|---|---:|---:|
| Python → JS · small record | 26.2 / 51.7 | 22.0 / 47.1 |
| Python → JS · 256 | 52.1 / 95.3 | 47.9 / 97.2 |
| Python → JS · 1,024 | 119.2 / 217.8 | 109.1 / 189.6 |
| JS → Python · small record | 38.7 / 80.6 | 35.2 / 79.4 |
| JS → Python · 256 | 43.5 / 101.5 | 36.5 / 90.5 |
| JS → Python · 1,024 | 59.5 / 129.4 | 43.2 / 97.7 |

For 64,000 calls per build, summed process CPU fell from 3,312.5 to 3,031.25 ms, about 8.5%. CPU sampling includes group control and result collection. The observed Windows accounting quantum of 15.625 ms is unsuitable for per-call estimates. The highest recorded peak fell from 67.82 to 67.23 MiB. These measurements do not guarantee a speedup on every machine or launch.

The full suite passed 32 CTests. All 11 embedded tests ran again after the last small-record conversion change. The large-graph and multi-heap stress runs used the same engines and scheduler just before that conversion change.

## Reproduction

Use PowerShell 7 and the [native prerequisites](embedded-nativegc.en.md) from the repository root. Set `$before` to the absolute path of the previous instrumented host with its matching DLLs. Use a new output directory for GC. For a single build omit `--timed-before $before` and replace the ordinary comparison flags with `--only-auto`.

```powershell
./cpp/embedded/verify.ps1
$work = "target/embedded-runtime"
$exe = "$work/build/cpp/embedded/rutis-embedded-host.exe"
$p = "$work/packages"
$env:PATH = "C:/msys64/ucrt64/bin;" + $env:PATH
python -B cpp/tests/embedded_slices.py $exe $p --count 1000000 --output "$work/million.json"
python -B cpp/bench/embedded_gc.py $exe $p "$work/gc-slices" --timed-before $before
python -B cpp/bench/embedded_adaptive.py $exe $p "$work/ordinary.json" --focus --long-dense --compare-auto --before $before --launches 4 --scale 5
```
