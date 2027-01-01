# FTLC interrupts and work stealing

[中文](async.md) · [Raw data](async-measurements.json) · [Polling scheduler](README.en.md)

The [automatic scheduling and asynchronous I/O build](auto.en.md) removes manual markers. This page documents the `--async` control.

This Windows x64 experiment uses FTLC 0.4.27 and the Rutis C++ Core. The script builds a private compiler and runtime under `target/ftlc/preempt/async`. The installed toolchain, ordinary FTLC, CMake, resident compilation and project hot reload keep their existing build paths.

## What developers see

**Host developers** run these commands from the repository root. Use the same FTLC sources and compiler as the [polling build](README.en.md). The comparison also loads the Windows copy of `winsqlite3.dll`.

```powershell
python -B cpp/preempt/build.py --async --test --workers 1 --spares 0
python -B cpp/preempt/measure_async.py --rounds 3
```

The first command tests loops, exceptions, cancellation and shutdown cleanup. The second runs migration regressions, build measurements and runtime comparisons. It writes `target/ftlc/preempt/async-measurements.json`. One success line reads as follows.

```text
PASS 30 cross-thread resumes with rethrow and affinity checks
```

**Plugin authors** specify ordinary polling sources with `--plugin`. Reserve `--compute` for a separate, audited compute unit. This example runs a poll-free loop and a responsive service on one worker with compensation disabled.

```powershell
python -B cpp/preempt/build.py --async --workers 1 --spares 0 --entry cpp/preempt/async_bench.cpp --plugin cpp/preempt/async_bench.cpp --compute cpp/preempt/compute.cpp
.\target\ftlc\preempt\rutis-preempt.exe compute
```

The compiler emitted these audit lines. The linker skips eliminated, folded or ineligible functions. Look for a final `rutis async` line for each function. Passing `--compute` without any usable ranges fails the build.

```text
rutis leaf crunch eligible=1
rutis async crunch 63 bytes
```

```text
ftlc: error: no interruptible Rutis compute leaves
```

**Plugin maintainers** can set `plugin.native_migratable = true;` to let a suspended callback resume on another worker. Migration defaults to off. Each plugin generation remains serial. Separate invocations can still land on different workers. Keep the default for callbacks that depend on native TLS, thread-bound handles or ownership of foreign locks. The default Core deadline yields `native call timed out` when a call cannot finish in time.

## How it works and where it stops

- The [compiler patch](async_compiler.py) checks IR and x64 output for leaf functions defined in selected files. It rejects calls, system operations other than atomic loads, explicit AVX-512 targets and setjmp paths. The linker emits up to 256 address ranges. Review the files for reentrancy. Keep them free of locks, foreign callbacks, thread dependencies and custom assembly. Ordinary plugin sources retain loop checks.
- The [interrupt entry](interrupt.inc) uses FTLC's Windows register save and restore path. Each active pool has a monitor using a high-resolution one-shot timer. Only registered workers executing within an approved range transfer to the scheduler. Interrupted frames remain pinned through resumption. Interrupts defer cancellation to ordinary safe points. A permanent loop needs its own stop condition or a polling cancellation path. The default `--quantum` is 250 microseconds. Timer resolution and OS scheduling affect actual latency.
- The [scheduler](scheduler.inc) publishes suspended stacks to per-worker queues only after returning to the scheduler stack. Idle workers can steal fresh jobs and eligible continuations. A pool mutex protects queue operations. Generated code addresses six exception slots in fiber storage so an optimized function can retain those addresses across a switch. User TLS remains bound to the OS thread, as described in the [Windows fiber documentation](https://learn.microsoft.com/en-us/windows/win32/procthread/fibers).
- In managed callbacks, FTLC `std::mutex` parks contending fibers with a 250 microsecond retry target and pins holders until unlock. This includes disposal callbacks. The compiler runtime also parks fibers for `sleep_for` and `sleep_until`. It cannot infer ownership in other synchronization primitives, condition variables or foreign libraries, or resolve deadlocks.
- When a worker has run for 6 ms without returning and runnable work is waiting, the pool can add workers on demand. Defaults are four base workers and up to four reusable spares, plus a monitor and the host owner. A blocked syscall or foreign DLL still occupies its original worker. A busy DLL still consumes CPU. Continuations pinned to a blocked worker also wait for its return. Calls can time out after the cap is reached. Use separate processes for hard termination, crash isolation or untrusted code.

This experiment borrows the distinction between [preemptible execution](https://go.dev/src/runtime/preempt.go) and [scheduling capacity during blocking calls](https://go.dev/src/runtime/proc.go) from Go. It uses Windows fibers and lacks growable stacks, general stack maps and forced cancellation of foreign code.

## Measurements

Intel Core Ultra X7 358H, 16 logical processors, Windows 11 x64. Each value is the median of three per-run statistics. Each process starts the real Rutis Core and warms up with 50 calls before starting blockers. We time the first request separately, allow 350 ms without requests, then call an independent plugin's `ping` repeatedly for 400 ms. P99 covers only the last window. The two CPU columns report process CPU time divided by elapsed time in the two windows, in logical cores. Short windows can round to zero at process timer resolution. Memory is sampled before releasing blockers. After a timeout the harness releases the blocker and checks service recovery.

`polling` is the previous one-worker control. `interrupt` uses one worker with compensation disabled. `pool` adds up to four spares to one worker. `parallel` uses four workers with compensation disabled. Each new scheduler also has a monitor. The spares column counts spares actually created.

| Mode and load | First ms | P99 µs | Calls/s | Load CPU | Busy CPU | WS MiB | Private MiB | Spares | Timeouts |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| polling/idle | 0.008 | 21.0 | 126302 | 0.00 | 0.66 | 6.12 | 25.91 | 0 | 0/3 |
| polling/poll | 0.519 | 313.1 | 3924 | 0.94 | 0.94 | 5.32 | 25.94 | 0 | 0/3 |
| polling/compute | 1006.361 | — | 0 | 0.98 | — | 5.29 | 25.90 | 0 | 3/3 |
| polling/sleep | 75.867 | 25667.0 | 41 | 0.00 | 0.00 | 5.29 | 25.93 | 0 | 0/3 |
| polling/mutex | 1012.442 | — | 0 | 0.00 | — | 5.29 | 25.90 | 0 | 3/3 |
| polling/sqlite | 1004.218 | — | 0 | 0.98 | — | 6.07 | 26.05 | 0 | 3/3 |
| polling/event | 1008.094 | — | 0 | 0.00 | — | 5.28 | 25.90 | 0 | 3/3 |
| polling/srw | 1005.759 | — | 0 | 0.00 | — | 5.29 | 25.91 | 0 | 3/3 |
| interrupt/idle | 0.008 | 26.1 | 110869 | 0.00 | 0.86 | 6.15 | 26.11 | 0 | 0/3 |
| interrupt/poll | 0.521 | 326.9 | 3925 | 0.98 | 1.05 | 5.46 | 26.14 | 0 | 0/3 |
| interrupt/compute | 1.403 | 1732.5 | 945 | 1.03 | 0.98 | 5.45 | 26.14 | 0 | 0/3 |
| interrupt/sleep | 0.027 | 22.9 | 119204 | 0.00 | 0.98 | 6.26 | 26.14 | 0 | 0/3 |
| interrupt/mutex | 0.016 | 22.1 | 123576 | 0.00 | 0.74 | 6.25 | 26.14 | 0 | 0/3 |
| interrupt/storm | 1.113 | 2057.9 | 898 | 0.98 | 1.01 | 5.62 | 26.61 | 0 | 0/3 |
| pool/sqlite | 6.774 | 22.1 | 135758 | 1.02 | 1.68 | 7.17 | 34.52 | 1 | 0/3 |
| pool/event | 6.956 | 21.8 | 127767 | 0.04 | 0.78 | 6.29 | 34.37 | 1 | 0/3 |
| pool/srw | 6.685 | 22.8 | 126215 | 0.00 | 0.90 | 6.29 | 34.36 | 1 | 0/3 |
| pool/events4 | 6.731 | 25.9 | 107334 | 0.00 | 0.82 | 6.31 | 47.09 | 4 | 0/3 |
| pool/saturated | 1010.913 | — | 0 | 0.00 | — | 5.60 | 47.09 | 4 | 3/3 |
| parallel/storm | 1.016 | 1633.9 | 1737 | 3.83 | 3.74 | 5.74 | 39.36 | 0 | 0/3 |

`poll` is an instrumented loop. `compute` and `storm` use one and sixteen poll-free tasks respectively. The three interrupt-enabled compute scenarios recorded 12,413 interrupts in total. Each task's final checksum was verified independently. `sleep` repeats a 25 ms sleep. `mutex` and `srw` contend for an FTLC `std::mutex` and an exclusive Windows SRW lock. `sqlite` executes a recursive query inside the system SQLite DLL. `event`, `events4` and `saturated` wait on unsignalled events in one, four and five workers respectively.

The [migration regression](migration.cpp) forces a thief to resume a stack while the original worker is in a system wait. All 30 runs changed thread IDs, preserved rethrow and passed lock affinity checks. Time from submitting the blocking plugin to resumption was 7.008 ms at the median, ranging from 6.565 to 7.548 ms. This includes detection and starting the spare.

The [build measurement](measure_async.py) compiles all Rutis C++ library sources and the same benchmark with `-O3 -j4 --cache=off`. It includes linking and excludes bootstrapping the private compiler.

| Build | Wall ms | CPU ms | Peak WS MiB | Peak commit MiB | EXE MiB |
|---|---:|---:|---:|---:|---:|
| polling | 700.8 | 2015.6 | 429.8 | 588.2 | 2.689 |
| interrupt | 707.1 | 1984.4 | 434.0 | 592.0 | 3.263 |
| pool | 709.5 | 2015.6 | 432.2 | 589.8 | 3.265 |
| parallel | 703.4 | 2015.6 | 433.9 | 621.0 | 3.265 |
