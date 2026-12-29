# Runtime detection of sporadic blocking in FTLC

[中文](learning.md) · [Raw samples](learning-measurements.json) · [Previous per-call isolation](adaptive.en.md)

## What developers see

**Plugin authors** use ordinary named DLL imports. The test repeatedly passes the same pointer at the same call site. No classification, function registration or `rutis::blocking` call is required.

```cpp
extern "C" __attribute__((import_module("rutis-fixture.dll"),
                           import_name("vendor_intermittent")))
unsigned occasional(RareInput*);
```

**Host developers** follow the [toolchain instructions](README.en.md) for FTLC 0.4.27 on Windows x64. The private build uses the modified compiler. Standard FTLC, CMake and resident hot reload builds keep their existing paths.

```powershell
python -B cpp/preempt/build.py --auto --workers 1 --spares 0 --test
python -B cpp/preempt/build.py --auto --workers 1 --spares 0 --foreign-mode guarded --test
python -B cpp/preempt/measure_learning.py --rounds 5
```

The [measurement script](measure_learning.py) requires MinGW GCC with `libsqlite3-0.dll` in the same directory. It writes `target/ftlc/preempt/learning-measurements.json` by default. The option mismatch and missing library diagnostics are

```text
build.py: error: --foreign-mode requires --auto
RuntimeError: Expected libsqlite3-0.dll beside the MinGW C compiler
```

These two `--test` runs printed the following lines. The final two counts vary with scheduling.

```text
PASS 12 startup loops, nested calls, restart, exception TLS, stuck service and timer, 14 total destructors, 12 cleanups, 218 preemptions, 39 parks
PASS 12 startup loops, nested calls, restart, exception TLS, stuck service and timer, 14 total destructors, 12 cleanups, 206 preemptions, 40 parks
```

| Build policy | Frequent short calls | First unexpected long wait |
|---|---|---|
| `learn`, the `--auto` default | Directly on the worker after warmup | An already direct call holds the lane until it returns. Later calls remain isolated |
| `--foreign-mode guarded` | Hand off successive calls to a system pool callback | Isolated, leaving the worker available to peers |
| `--foreign-mode queued` | Earlier per-call external queue | Isolated |
| `--thread-bound vendor.dll` | Preserve caller thread for the named library | Each wait can occupy the worker. Used as the direct control |

## Implementation and limits

- The [FTLC Win64 backend](foreign_compiler.py) assigns IDs to eligible direct imports by DLL and export name. Aliases of one export share a profile. The first 1,024 entries per process can learn. Additional entries stay isolated. The [previous ABI and library restrictions](adaptive.en.md) apply. Keep libraries with thread identity requirements on their original thread. Indirect pointers and arbitrary instructions within DLLs do not receive this transformation.
- The [runtime](learn.inc) initially uses the system pool. It excludes queuing time when measuring native execution. A streak of 16 calls taking at most 10 µs each with completion gaps no greater than 5 ms establishes a hot import. The monitor checks both export ID and invocation sequence. Observing the same invocation for at least 2 ms, or measuring at least 2 ms on return, routes subsequent calls through isolation. These experimental wall-time thresholds also cover CPU work and OS descheduling.
- Slow classifications persist for the process lifetime, even after many more short calls. A direct native operation already in progress cannot be cancelled, migrated or replayed. An operation that never returns can stall the sole worker indefinitely. Hosts requiring first-call protection should select `guarded`.
- [System pool handoffs](extended.inc) share the two existing foreign execution slots. A callback can wait about 24 µs for another request. A caller checks briefly for a handoff result, parking after roughly 2 µs or on arrival of new work. The existing queue handles missed handoffs. The stack, arguments, return value and native error code stay valid. Sustained handoffs cost additional CPU. Running operations must return. Two permanent blockers can exhaust the foreign slots. Submission failure retains the previous fallback to the caller. The tests count such failures.

## Method

Real Rutis C++ Core, one worker, zero spares, FTLC `-O3 -j4 --cache=off`, five rounds rotating build and execution order. The [fixture](vendor_probe.c) was compiled independently using GCC. The short-call test repeatedly calls a constant-returning export for 350 ms alone, then alongside a peer service for 400 ms. Each process warms the peer with 50 calls.

The [sporadic test](rare_bench.inc) invokes one export 50,000 times per run. The DLL uses a seed to choose four calls that request an 80 ms sleep. Actual sleep duration depends on system scheduling. Each policy sees the same positions in each round. The DLL increments a counter and records native thread IDs. The test checks results and order on every invocation. On entering a wait the DLL signals the host, which immediately requests the peer service and keeps calling until the end signal. A post-return acknowledgment keeps successive Windows auto-reset events from coalescing. Signals serve measurement only.

Tables show medians of per-round observations. First latency measures the first peer request issued after the DLL signals its first wait. Later latency pools the corresponding first requests for the other 15 waits. Sample counts vary across policies. P99 can hide one long lapse. CPU measures process logical cores. Thread counts are snapshots including OS threads and do not indicate peaks. Build times include the host, scheduler and linking. They exclude compiler bootstrap and the fixture build.


## One function with no wait on 99.992% of calls

Windows 11 x64 build 26300, 16 logical processors. The four policies ran a combined one million mixed calls with 80 waits. Latencies refer to the independent service.

| Policy | First response in first wait, µs | First response in later waits, µs | Requests completed in first wait | Waits with progress | Run P99, µs |
|---|---:|---:|---:|---:|---:|
| `direct` | 81,865.1 | 92,007.6 | 0 | 0/20 | 93,348.0 |
| `queued` | 43.6 | 27.5 | 11,055 | 20/20 | 22.9 |
| `learn` | 90,426.2 | 29.6 | 0 | 15/20 | 23.1 |
| `guarded` | 34.9 | 26.5 | 10,062 | 20/20 | 23.2 |

First waits occurred on calls 9,636, 11,248, 11,580, 8,537 and 9,299. In each `learn` run, the first 16 calls were isolated and subsequent calls ran directly through the first wait. The monitor detected the long call before it returned in all five runs. By then it was already running on the worker. First responses took 82.36–90.89 ms. The slowest first response across the next 15 waits took 67.3 µs. With `guarded`, the slowest first response across all 20 waits took 68.0 µs. Choose `guarded` if the service cannot tolerate the initial pause.

| Policy | Run time, ms | CPU cores | Working set, MiB | Private bytes, MiB | Sampled threads |
|---|---:|---:|---:|---:|---:|
| `direct` | 420.2 | 0.15 | 5.72 | 26.23 | 6 |
| `queued` | 771.0 | 1.32 | 6.54 | 26.57 | 8 |
| `learn` | 422.6 | 0.84 | 6.34 | 26.38 | 7 |
| `guarded` | 416.3 | 0.90 | 6.46 | 26.38 | 7 |

Each run includes four waits and post-return acknowledgments. Fixed direct calls used less CPU because the peer could complete no requests during the waits. Compare short-call throughput separately below.

## Frequent short calls and build costs

| Policy | Calls/s alone | Calls/s with peer | Peer P99, µs | CPU cores alone / with peer | Working set / private bytes, MiB | Sampled threads |
|---|---:|---:|---:|---:|---:|---:|
| `direct` | 146,977,333 | 143,678,825 | 316.3 | 0.98 / 1.05 | 6.06 / 26.26 | 6 |
| `queued` | 127,379 | 115,463 | 20.5 | 0.80 / 1.33 | 6.96 / 26.70 | 8 |
| `learn` | 13,107,702 | 12,086,871 | 69.0 | 0.98 / 1.13 | 6.32 / 26.41 | 7 |
| `guarded` | 3,066,436 | 1,936,868 | 14.8 | 1.96 / 2.58 | 7.43 / 26.50 | 8 |

Alone, `learn` and `guarded` delivered 102.9 and 24.1 times the throughput of queuing each call. Timing and scheduler checks still apply to `learn`. Its throughput reached 8.9% of fixed direct calls for this trivial export. These ratios do not predict throughput for plugins doing significant work.

| Policy | Build, ms | Peak build working set, MiB |
|---|---:|---:|
| `direct` | 779.9 | 454.0 |
| `queued` | 735.5 | 451.2 |
| `learn` | 730.7 | 451.0 |
| `guarded` | 747.8 | 452.4 |

## External SQLite and regressions

Run `python -B cpp/preempt/measure_sqlite_spikes.py --rounds 5`. See the [test](sqlite_spikes.cpp), [script](measure_sqlite_spikes.py) and [raw results](sqlite-spikes.json). Unmodified SQLite 3.55.0 runs and resets one prepared query 20,000 times per round. A second connection holds an exclusive lock on calls 4,000, 8,000, 12,000 and 16,000 until the query times out. Each run returned 19,996 `SQLITE_ROW` and four `SQLITE_BUSY` results with reset codes checked on every iteration. The configured busy timeout was 80 ms. The table reports measured wall time. The host begins issuing service requests on a signal immediately before entry to `sqlite3_step`. Latencies summarize the first requests across 20 contention events per policy.

| Policy | Direct step / reset per run | Step wait, ms | First response, µs | Worst first response, µs | CPU cores | Working set / private bytes, MiB |
|---|---:|---:|---:|---:|---:|---:|
| `learn` | 0 / 19,984 | 432.3 | 48.7 | 162.2 | 1.19 | 6.90 / 26.86 |
| `guarded` | 0 / 0 | 432.3 | 46.9 | 143.8 | 1.23 | 6.88 / 26.86 |

The peer made progress during all 40 contentions. Only `reset` qualified for direct calls under `learn`. This case checks independent profiles within a library and correct results. The separate fixture above covers an unexpected wait after promotion.

Both policies passed additional checks for an immediately blocking cold call, two aliases of the same export, independent learning across exports, 12 mixed arguments and `LastError`, eight concurrent foreign waits and eight competing SQLite writers. No external submission failures or spare worker starts were observed. Further `learn` checks passed for extended I/O (10 runs), sockets (3), async lifecycles (10), 105 configuration cases, architecture, core promises, the native example and unwinding (3). Both builds also passed `--test`.
