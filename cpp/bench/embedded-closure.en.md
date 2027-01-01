# V8 marking closure, relocation and memory allocation

[中文](embedded-closure.md) · [Build](../embedded.en.md) · [Previous experiment](embedded-yield.en.md)

> Historical experiment. To replay these steps, [restore the snapshot](../archive/README.en.md). See the [current scope](../../docs/design-cpp-transition-2026-12-31.en.md) for the maintained features.

**The maximum observed pause did not stay below 10 ms.** This experiment modifies the V8 embedded in Node.js and the rutis owner loop. The plugins and third-party packages are unchanged. V6 and V7 identify consecutive experiments on the same upstream V8 version.

## Work budgets

| Path | Work that can yield | Synchronous work and safeguards |
|---|---|---|
| [Marking closure](../archive/original/embedded/native/rutis-trial.inc) | Publish main-thread barrier entries and rescan precise roots early. The [ephemeron queue](../archive/original/embedded/native/rutis-weak.inc) examines up to 1,024 pairs per step, with up to eight waves and a 4,096-step escape to V8. During cleanup, host assists request 250 µs or 128 KiB each, with at most four consecutive assists. | A root scan is still one operation. Newly discovered live values enter the marking worklist. Pending edges rejoin V8 before collection or shutdown. Trials reuse their labelled root scan. The final safepoint must converge over the stack, late roots, embedder edges and ephemerons. An intermediate negative result cannot establish death. |
| [Relocation](../archive/original/embedded/native/inject.py) | An ordinary major cycle takes at most four sorted old space candidates with at most 384 KiB of estimated live data. Other pages stay in place for reevaluation. With MinorMS, eligible young pages can be promoted whole when estimated copying would exceed 128 KiB and old space has room. | Copies and pointer repair for this cycle finish before plugins resume. No partial forwarding state escapes. Low memory, forced compaction and other spaces such as code are outside the ordinary old space limit. Deferred compaction can retain fragmentation. |
| [Storage commitment](../archive/original/embedded/native/rutis-reserve.inc) | For predicted [append-only Smi Set growth](../archive/original/embedded/native/rutis-set.inc) to capacities of 65,536 through 1,048,576, reserve a private region, commit and initialize at most 256 KiB per turn, and index up to 2,048 entries per step. | The private region contains only immediate values and a read-only root. V8 still performs large object growth and accounting checks. Only a matching allocation can use the prepared data. GC invalidates outstanding address receipts. Cancellation, clear, deletion, mixed keys and failed predictions discard work or use ordinary allocation. General objects, arrays, Maps, native extensions and page faults can still block. |

Byte and item limits cannot impose a deadline on scanning an individual object, running a callback, OS scheduling or page faults. Committed storage adds to process memory before adoption.

## Workload and validation

Windows x64, 16 logical processors, Release host, Microsoft libnode 26.15.0 and CPython 3.14.10. Both versions use the same CPython DLL. The [plugins](../archive/original/tests/embedded_drain.py) exercise PyPI humanize 4.12.1 and crc32c 2.9.post0, plus npm semver 7.7.2 and @node-rs/crc32 1.10.6 for formatting, version parsing, checksums and updates. The plugins generate the graph. Each heap has ten million records, one million cyclic subgraphs with aliases and one million weak targets. One cycle spans the heaps. Python observes additional sets. JS observes every tenth row with a WeakRef and FinalizationRegistry registration. All JS registrations happen in one call with `--batch-setup` disabled.

Each run uses a new process. With strong roots present, check identity after a throwing write, cycles, aliases and all weak targets. Interrupted runs insert a read after some weak slots have been staged. All one million targets must still be readable with no premature callbacks. After release, check one million callbacks on each side, zero duplicates, zero survivors and empty cleanup queues. A broken reload must preserve service and a valid update must activate the new version. These tests cover the scenarios described here.

The [native regression](../archive/original/tests/embedded_v8_gc.cpp) also checks an 8,192-link live WeakMap chain, 32,768 dead keys, exit and reentry mid-wave, clear after partial commitment, adoption across GC, an old iterator, late roots and pointer repair. The fragmentation case keeps 5,000 of 640,000 records and checks each survivor after each of five major collections. Both young generation configurations ran five times each. Deferred page counts can include the same page in several cycles. Evacuation counts include other spaces. The native regression checks the wave size directly. WeakRef counts in the scale test do not measure WeakMap edges.

## Measurements

Of 19 scale attempts, 11 completed. V7 completed 7/13 and V6 completed 4/6. Conditions and run counts differ, so these fractions only account for samples. All seven completed V7 runs passed liveness, callback and update checks. Each exceeded 10 ms at some point. In the ordinary default run maximum Set step time fell from 4.60 to 0.20 ms, while maximum V8 GC time rose from 6.63 to 8.21 ms. Python disposal after release brought the overall maximum to 11.61 ms. In the interrupted default run, admission after undo fell from 3.09 to 1.84 ms and the overall maximum fell from 28.24 to 21.01 ms. Each default group has only one complete trace. The measurements cannot establish a stable improvement ratio.

Durations are in ms. The overall maximum is the longest timed V8, CPython or host phase across the trace from construction through reload and shutdown. Wall time includes descheduling. Nested events overlap. These events cannot establish a simultaneous process-wide stop or bound a business request, uninstrumented allocation or plugin loop. Cleanup starts just before dropping the last root and ends after final validation. It includes probes and roughly 30 ms polling intervals. CPU-ms sums process thread time over that interval. Memory is the process working set.

The first table covers completed runs at the default one-second deadline with no injected load. Values are medians of per-run statistics except Worst, the largest overall maximum. In the detailed table CPU is median system use sampled roughly every 0.5 seconds. Busy is the percentage of samples reaching 95%. Gate covers undo through JS admission. Read includes queueing, traversal and return. Both are zero without interruption. Move+finish includes additional work beyond the last three subphases. A dash denotes missing instrumentation in the prior version.

| Group | Runs | CPU% | V8-p99 | V8-max | Post-max | All-max | Worst | Wall-ms | CPU-ms | Peak-MiB | End-MiB |
|---|---|---|---|---|---|---|---|---|---|---|---|
| v6 | 1 | 33.0 | 2.67 | 6.63 | 9.04 | 9.04 | 9.04 | 3133 | 5578 | 3142 | 662 |
| v7 | 1 | 39.8 | 2.65 | 8.21 | 11.61 | 11.61 | 11.61 | 3563 | 6625 | 3143 | 665 |
| interrupt6 | 1 | 46.7 | 3.99 | 28.06 | 28.24 | 28.24 | 28.24 | 5043 | 9828 | 3152 | 661 |
| interrupt7 | 1 | 45.1 | 2.54 | 20.63 | 21.01 | 21.01 | 21.01 | 4202 | 8984 | 3185 | 663 |

### Individual runs

| Case | Limit-s | CPU% | Busy% | Young | Major | Python-GC | Set | Gate | Read | Max | Phase | Build-ms | Wall-ms | CPU-ms | Peak-MiB |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| interrupt6-busy-b | 15 | 100.0 | 100.0 | 15.32 | 29.89 | 10.17 | 8.51 | 3.61 | 1201.15 | 37.29 | trace | 5802 | 10493 | 8391 | 3171 |
| interrupt6b | 1 | 46.7 | 3.0 | 3.99 | 28.06 | 3.08 | 4.16 | 3.09 | 973.30 | 28.24 | v8-finalizers | 4382 | 5043 | 9828 | 3152 |
| interrupt7-busy-a | 15 | 61.0 | 8.3 | 3.48 | 20.82 | 4.22 | 0.20 | 3.63 | 693.38 | 21.06 | v8-finalizers | 5029 | 4659 | 10031 | 3169 |
| interrupt7-busy-boot | 15 | 100.0 | 100.0 | 61.70 | 68.64 | 35.05 | 4.62 | 9.22 | 3527.59 | 68.64 | v8-gc | 22466 | 16301 | 9406 | 3140 |
| interrupt7-busy-c | 15 | 100.0 | 100.0 | 18.33 | 39.23 | 6.60 | 1.61 | 1.17 | 1104.05 | 40.52 | v8-finalizers | 6800 | 11700 | 8266 | 3166 |
| interrupt7b | 1 | 45.1 | 0.0 | 2.54 | 20.63 | 3.64 | 0.15 | 1.84 | 602.59 | 21.01 | v8-finalizers | 4721 | 4202 | 8984 | 3185 |
| v6-busy-b | 15 | 82.6 | 38.1 | 35.00 | 6.61 | 17.14 | 4.85 | 0.00 | 0.00 | 35.00 | v8-gc | 6988 | 3658 | 6391 | 3158 |
| v6b | 1 | 33.0 | 0.0 | 4.94 | 6.63 | 4.36 | 4.60 | 0.00 | 0.00 | 9.04 | python-dispose | 4480 | 3133 | 5578 | 3142 |
| v7-busy-a | 15 | 100.0 | 100.0 | 40.07 | 16.27 | 40.64 | 2.21 | 0.00 | 0.00 | 40.64 | cpython-gc | 13171 | 7302 | 6875 | 3149 |
| v7-busy-b | 15 | 100.0 | 100.0 | 20.91 | 11.53 | 9.76 | 5.22 | 0.00 | 0.00 | 21.77 | python-dispose | 7253 | 13809 | 5328 | 3155 |
| v7b | 1 | 39.8 | 0.0 | 3.71 | 8.21 | 4.23 | 0.20 | 0.00 | 0.00 | 11.61 | python-dispose | 4501 | 3563 | 6625 | 3143 |

### Longest V8 major collection in each run

| Case | Total | Mark | Clear | Sweep | Move+finish | Evacuation | Fix-up | Epilogue |
|---|---|---|---|---|---|---|---|---|
| interrupt6-busy-b | 29.885 | 13.864 | 0.169 | 0.582 | 15.165 | — | — | — |
| interrupt6b | 28.062 | 26.453 | 0.142 | 0.146 | 1.208 | — | — | — |
| interrupt7-busy-a | 20.822 | 10.769 | 0.136 | 0.606 | 9.191 | 6.752 | 0.702 | 0.002 |
| interrupt7-busy-boot | 68.642 | 16.274 | 15.036 | 0.527 | 36.699 | 36.007 | 0.623 | 0.012 |
| interrupt7-busy-c | 39.226 | 22.005 | 0.275 | 0.603 | 16.233 | 13.416 | 0.787 | 0.004 |
| interrupt7b | 20.628 | 10.893 | 0.199 | 0.599 | 8.796 | 6.074 | 0.740 | 0.002 |
| v6-busy-b | 6.607 | 0.450 | 0.567 | 4.147 | 0.447 | — | — | — |
| v6b | 6.634 | 0.416 | 0.133 | 0.676 | 5.322 | — | — | — |
| v7-busy-a | 16.274 | 0.376 | 0.148 | 0.717 | 14.582 | 0.041 | 0.446 | 0.004 |
| v7-busy-b | 11.534 | 0.369 | 0.162 | 0.648 | 10.228 | 0.148 | 0.771 | 0.002 |
| v7b | 8.208 | 0.410 | 0.213 | 0.548 | 6.931 | 0.236 | 0.623 | 0.001 |

### Incomplete attempts

| Case | Limit-s | CPU% | Min-free-MiB | Driver-line | Error |
|---|---|---|---|---|---|
| interrupt6c | 1 | 100.0 | 5910 | 181 | native call timed out |
| interrupt7-busy-b | 15 | 100.0 | 7564 | 150 | startup deadline (20 s) |
| interrupt7-busy-default | 1 | 100.0 | 3981 | 181 | native call timed out |
| interrupt7-busy-memory | 15 | 100.0 | 554 | 150 | startup deadline (20 s) |
| interrupt7a | 1 | 53.3 | 1803 | 181 | native call timed out |
| v6c | 1 | 100.0 | 2858 | 170 | native call timed out |
| v7-busy-default | 1 | 100.0 | 7352 | 181 | native call timed out |
| v7a | 1 | 66.3 | 4947 | 181 | native call timed out |


## Saturation, interruption and failures

Concurrent builds ran on the same machine. Saturation came from those builds or one arithmetic worker per logical processor, bounded by the run or 90 seconds. The `busy` label indicates intent. Use measured load to interpret each run. During `v7-busy-a` and `interrupt7-busy-boot` every sample reached 95% without synthetic load. The latter had a minimum of 99.8%. Median utilization during `interrupt7-busy-a` was only 61%.

- During the ordinary saturated run CPython GC reached 40.645 ms and V8 young collection reached 40.066 ms. For its longest major collection, move and finish took 14.582 ms, with only 0.041 ms and 0.446 ms in evacuation and pointer repair. Copying alone cannot explain the interval.
- Interrupted cleanup under saturation restored 65,531 staged weak slots. JS could reenter after 9.225 ms. The full request including recovery, traversing one million targets and returning took 3,527.59 ms. There were 157 V8 GC events over 10 ms. The longest took 68.642 ms, including 16.274 ms marking, 15.036 ms clearing, 36.007 ms in the evacuation copy phase and 0.623 ms fixing pointers. These wall times include scheduling delays and cannot measure pure copy bandwidth. Each of the two runs prepared 40,652,800 bytes in 160 commitments and adopted five backing stores. They deferred seven and six candidate pages respectively.

In one interrupted comparison under synthetic saturation, maximum Set step time fell from 8.51 ms in V6 to 1.61 ms in V7. Admission after undo fell from 3.61 to 1.17 ms. Maximum V8 major pause rose from 29.89 to 39.23 ms and the overall maximum from 37.29 to 40.52 ms. Cleanup wall time increased from 10.49 to 11.70 s, process CPU fell from 8.39 to 8.27 s, and peak working set fell from 3,171 to 3,166 MiB. Other compilation activity varied. Two samples cannot establish an overall speedup.

The host defaults to a one-second call deadline. Both default attempts under synthetic saturation timed out in `source.link` before final cleanup. Two early V7 attempts without synthetic load also timed out there. To observe cleanup, a diagnostic entry point sets only the call deadline to 15 seconds. Two attempts failed to start within the 20-second readiness deadline. Subsequent `-boot` and pressure3 runs extended only the test driver's initial readiness wait to 120 seconds, leaving the per-call limits in the table unchanged. Capacity waits without a launch appear in the scheduler logs and are excluded from the attempt counts. Two additional V6 default attempts timed out during construction and linking respectively. Further optional repetitions were still queued when sustained load returned and the queue was stopped. Incomplete and unlaunched runs do not enter successful-run timing statistics.

## Regression

Two CTest runs under contention passed 25/34 and 32/34. In the second run `embedding` could not obtain its example service and `embedded-hidden` did not observe complete release within seven seconds. Both passed on rerun. The subsequent full run passed 34/34. An initial fragmentation fixture failed to trigger relocation once. With sparser survivors, both young generation modes passed all ten repetitions combined, with 20 pages queued across five major cycles in each run. Two replays on pristine archives matched the 27 Node/V8 and four CPython source files used in the build.

## Reproduction

Rebuild libnode and the host together. The evidence archive includes `libnode-v8.patch` for `deps/nodejs` at v8-jsi revision `f4733d37c16700aae7f43d3c5c2ecf3e9097bc75`, with LF line endings. It includes the embedded engine and N-API changes. The normal repository build uses `inject.py` to generate these files, so skip manual patch application with that workflow. Run the native regression through [verify.ps1](../embedded/verify.ps1). The scale commands take a matching host and the package fixture directory. For V6 use `--require-v6`. The evidence archive also includes raw traces, the load generator, a test-only deadline driver, summary scripts and binary hashes.

```powershell
python -B cpp/tests/embedded_drain.py $hostExe $packages normal.json --count 10000000 --weak 1000000 --complex --require-v7
python -B cpp/tests/embedded_drain.py $hostExe $packages interrupted.json --count 10000000 --weak 1000000 --complex --require-v7 --interrupt
```
