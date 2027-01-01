# Young collections, Set growth and interruption in V8

[中文](embedded-yield.md) · [Host build](../embedded.en.md) · [V5 reference](embedded-epoch.en.md)

> Historical experiment. To replay these steps, [restore the snapshot](../archive/README.en.md). See the [current scope](../../docs/design-cpp-transition-2026-12-31.en.md) for the maintained features.

**The longest timed event did not consistently stay below 10 ms.** Both plugins ran unchanged, without `--batch-setup`. This Windows x64 prototype can still block during final closure, forced collection, table allocation, user callbacks and scheduling delays.

## Where execution can yield

| Path | Incremental work | Synchronous work and fallbacks |
|---|---|---|
| [Young generation](../archive/original/embedded/native/inject.py) | V8 MinorMS starts concurrent marking at 45% with a 2 MiB nursery limit. Concurrent visitors return work through existing publication points after reaching 256 KiB. Empty pre-sized holey arrays with at least 4 MiB of backing storage allocate that storage directly in old space. | A single object can exceed the check threshold. Root review, parallel closure and promotion still need a safepoint. A cycle may start without a concurrent phase. MinorMS can retain weak targets until a major collection. |
| [Set](../archive/original/embedded/native/rutis-set.inc) | One plan per owner tracks an append-only table with 16,384 to 524,288 entries of capacity. At 75% occupancy it starts preparing an index for immediate integer keys. Each turn copies at most 2,048 entries. Growth appends a tail of up to 2,048 keys and links the iterator successor before switching tables. The old table has a weak handle. The shadow retains no user objects. | Table allocation and initialization remain synchronous. Deletion, clear, non-Smi keys, an excessive tail, another plan or unsupported capacities use stock growth. Map, WeakMap and Python set are unchanged. |
| [Final confirmation](../archive/original/embedded/native/rutis-epoch.inc) | Batch verification records up to 128 ranges within page-local mark bitmaps for each block of up to 2,048 entries. After the actual root, embedder and ephemeron fixed point, an all-zero summary permits skipping individual checks. | A nonzero range, mixed registries or excess fragmentation requires individual checks, restoration of late survivors and relocation records. Final bitmap reads and publication remain in the safepoint and scale with the graph. |
| [Interruption and marking](../archive/original/embedded/native/rutis-trial.inc) | A queued request restores one block per owner turn. JS runs once all strong roots are visible. Foreground V8 tasks, allocation, stack checks and idle owner turns can continue the interrupted marking cycle. Steps request 350 µs or 256 KiB of marking work. Positive weak edges have a 2,048-item budget. | V8 can defer finishing a retry up to 4,096 times. Reentry and conflicting GC synchronously restore the remaining journal. An unmarked bit alone never proves death. Forced collection can bypass the budget. |

## Measurement

Release builds ran on one shared Windows x64 workstation with 16 logical processors, Microsoft libnode 26.15.0, CPython 3.14.10 and eight platform workers. V5 and V6 used the same CPython DLL. The [plugins](../archive/original/tests/embedded_drain.py) used PyPI humanize 4.12.1 and crc32c 2.9.post0 plus npm semver 7.7.2 and @node-rs/crc32 1.10.6 for formatting, parsing, CRC and update checks. The graph is synthetic. Each side has 10M records, 1M cyclic subgraphs with aliases and 1M observed targets. One cycle connects the heaps. Python observes additional sets. JS samples every tenth record with both WeakRef and FinalizationRegistry.

Each run uses a fresh process. A deliberate exception follows a cross-heap write. The test checks identity, aliases, cycles and all weak observations with roots held. After releasing the roots it verifies exactly one callback per target, invalid weak reads and empty release queues. A syntax error leaves the previous service callable. A valid reload exposes the new version. Interruption runs read all targets after partial detachment.

The maximum spans all timed events logged from construction through reload and shutdown, including time off CPU. Nested timers overlap. A busy owner does not imply a process-wide stop. The restoration gate measures the wait from the first undo step until JS can resume. End-to-end reads also include queuing, visiting 1M targets and returning. Cleanup spans the last root release through callback and release queue verification, including service probes and roughly 30 ms polling intervals. CPU sums all process threads. Memory is peak working set.

## Results

For each version the main experiment used three ordinary and three interrupted runs with a one-second call limit, in fresh processes. Three additional runs marked `busy` used a separate test executable that called `Host::set_call_timeout` with 15 seconds. The default host, plugins and timers were unchanged. The 10 ms criterion applies to each run's longest timed event. System CPU is median machine utilization in that run. Cleanup and CPU are in seconds. Other times are in ms. Both versions ran on a shared workstation with other builds and some concurrent regression tests. Loads were not matched.

| Run | Call limit (s) | System CPU % | Young max | V8 max | All max | Longest timer | Cleanup (s) | Process CPU (s) | Peak MiB |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| v5b | 1 | 40.8 | 10.82 | 10.82 | 19.09 | v8-finalizers | 2.983 | 5.875 | 3146.8 |
| v5c | 1 | 26.7 | 9.95 | 9.95 | 12.00 | v8-finalizers | 2.938 | 5.641 | 3147.6 |
| v5d | 1 | 20.1 | 9.86 | 9.86 | 18.21 | v8-finalizers | 2.980 | 5.578 | 3145.5 |
| v6b | 1 | 42.8 | 6.01 | 6.90 | 9.47 | python-dispose | 3.099 | 6.141 | 3142.1 |
| v6c | 1 | 27.0 | 3.35 | 5.35 | 9.26 | python-dispose | 2.880 | 5.734 | 3157.6 |
| v6d | 1 | 36.2 | 3.38 | 25.72 | 25.87 | v8-finalizers | 2.975 | 5.844 | 3143.2 |
| interrupt5b | 1 | 30.1 | 10.08 | 25.64 | 25.64 | v8-gc | 4.131 | 9.125 | 3145.5 |
| interrupt5c | 1 | 31.4 | 10.12 | 23.51 | 23.51 | v8-gc | 4.078 | 9.203 | 3144.6 |
| interrupt5d | 1 | 23.2 | 10.72 | 25.81 | 25.81 | v8-gc | 4.101 | 8.891 | 3155.5 |
| interrupt6b | 1 | 51.2 | 3.63 | 16.52 | 16.79 | v8-finalizers | 4.430 | 9.562 | 3152.6 |
| interrupt6c | 1 | 26.4 | 3.48 | 13.71 | 13.90 | v8-finalizers | 4.201 | 9.125 | 3167.6 |
| interrupt6d | 1 | 23.7 | 4.55 | 9.90 | 10.12 | trace | 3.771 | 8.453 | 3176.3 |
| v5-busy-a | 15 | 100.0 | 20.18 | 22.75 | 29.98 | trace | 8.536 | 6.969 | 3149.2 |
| v6-busy-a | 15 | 100.0 | 8.54 | 40.70 | 41.06 | trace | 37.479 | 6.969 | 3141.3 |
| interrupt6-busy-a | 15 | 100.0 | 29.22 | 36.50 | 36.50 | v8-gc | 10.395 | 9.750 | 3152.8 |

| Run | Incremental young | Direct young | Set switches | Set turn max | Bitmap confirmed | Undo entries | Gate max | V8 assists | Owner assists | Read (ms) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| v6b | 738 | 3 | 6 | 4.43 | 1972801 | 0 | — | 0 | 0 | — |
| v6c | 801 | 3 | 6 | 4.95 | 1974864 | 0 | — | 0 | 0 | — |
| v6d | 721 | 3 | 6 | 4.24 | 1972801 | 0 | — | 0 | 0 | — |
| interrupt6b | 850 | 3 | 6 | 4.47 | 1978945 | 126976 | 2.53 | 0 | 978 | 665.47 |
| interrupt6c | 806 | 3 | 6 | 4.11 | 1972796 | 120827 | 2.54 | 2 | 975 | 644.95 |
| interrupt6d | 879 | 3 | 6 | 5.32 | 1983041 | 151552 | 3.28 | 3 | 975 | 662.32 |
| v6-busy-a | 701 | 8 | 6 | 20.20 | 1976906 | 0 | — | 0 | 0 | — |
| interrupt6-busy-a | 701 | 8 | 6 | 7.62 | 1972801 | 88064 | 1.94 | 2 | 974 | 1103.68 |

Two of three ordinary V6 runs and zero of three interrupted runs met the target. Median ordinary maxima fell from 18.21 to 9.47 ms. The worst ordinary run rose from 19.09 to 25.87 ms. The median of per-run V8 GC p99 values fell from 7.52 to 2.35 ms. Median young maxima fell from 9.95 to 3.38 ms. Median ordinary cleanup wall time was 2.980 → 2.975 s, process CPU 5.641 → 5.844 s, construction 3.884 → 4.441 s and peak working set 3,146.8 → 3,143.2 MiB. Both versions used a median of 19 threads with roots held. Median V6 working set was 662.0 MiB after cleanup and 179.1 MiB after reload.

Median interrupted maxima fell from 25.64 to 13.90 ms. V6 restored 120,827 to 151,552 slots in batches. The restoration gate lasted 2.53 to 3.28 ms. Owner turns helped remarking 975 to 978 times with individual assistance below 0.51 ms. Median end-to-end time to read 1M targets rose from 620.02 to 662.32 ms. Median cleanup rose from 4.101 to 4.201 s. Both versions used 9.125 CPU seconds. Peak working set rose from 3,145.5 to 3,167.6 MiB.

- In ordinary run `v6d`, finalizer work triggered a 25.72 ms major GC. Marking took 23.42 ms, clearing 0.18 ms and movement 1.84 ms. A 16.52 ms major GC in `interrupt6b` spent 5.44 ms marking and 10.16 ms moving objects. The enclosing finalizer timer includes the nested GC.
- Each V6 run published six incremental Set expansions. Each copy step processed at most 2,048 keys. A Set turn in `v6-busy-a` reached 20.20 ms. This timer includes allocation, initialization and possibly nested GC. It does not isolate the allocator.
- Bitmap confirmation counts slots. Observers and registry cells occupy separate slots. Each run committed about 2M weak slots. Each heap finished with 1M callbacks, zero duplicates and zero remaining weak targets. V8 and owner turns can share remarking. Either counter can be zero on a given run.
- Completed runs checked for lost log samples. Development runs `pilot`, `warm`, `interruptProbe` and smaller `mid` timed out under load. Their logs are included. The raw summary also identifies earlier scheduling variants `first`, `load6`, `loadedA`, `interruptLoad`, `interruptHigh` and early reference `v5pressurea`. They are excluded from the final comparison. All three pressure samples reached median CPU utilization of 100%. They cannot isolate algorithm costs.

## Tests and reproduction

The 33 existing CTest cases passed, as did the additional MinorMS case. Both young collectors were tested with JS reentry during rollback, 98,304 rescued slots, three late survivors, mixed keys, deletion, clear, iterators spanning growth and GC relocation. Additional runs exercised three and four heaps, 10,000 cycles per side, concurrent writers, expected rejection of invalid writes and 50 reloads per language. These checks cover the tested graphs, platform and scheduling paths.

The separate ordinary-call comparison used three launches and 57,600 calls. An earlier run that partially overlapped the scale tests is archived separately. For small objects and dense arrays of 256 and 1,024 elements, isolated Python → JS p50 values in µs were 26.55 → 27.80, 46.70 → 48.00 and 110.40 → 116.80. JS → Python values were 35.20 → 33.60, 36.60 → 36.10 and 46.50 → 45.10. The two call directions had different outcomes.

Follow the [build instructions](../embedded.en.md) to rebuild both engines and the host. Pass `-NativeGcRoot` and `-Benchmark` to `cpp/embedded/verify.ps1` to include both large-graph cases. To run them separately, supply the host executable, installed fixture root and an empty output directory. Both commands should finish with `PASS 10000000 1000000 [0, 1000000, 0, 0] [0, 1000000, 0, 0]`.

```powershell
python -B cpp/tests/embedded_drain.py $exe $fixtures "$out/weak.json" --count 10000000 --weak 1000000 --complex --require-v6
python -B cpp/tests/embedded_drain.py $exe $fixtures "$out/interrupt.json" --count 10000000 --weak 1000000 --complex --require-v6 --interrupt
```
