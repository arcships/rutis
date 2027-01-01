# Preemption for native plugins built with FTLC

[中文](README.md) · [Raw measurements](measurements.json)

This page covers the original polling scheduler. The optional [interrupt and work stealing scheduler](async.en.md) has separate results for poll-free code, third-party DLLs, system waits and lock contention.

## What developers see

**Host developers** can run these commands from the repository root on Windows x64. The build reads `target/ftlc/toolchain/ftlc.exe` and FTLC 0.4.27 sources in `target/ftlc/toolchain/upstream`. Override them with `FTLC` and `FTLC_SOURCE`. The private compiler and application go to `target/ftlc/preempt`. Standard FTLC, CMake, `--resident` and `--project` builds remain separate.

```powershell
python -B cpp/preempt/build.py --workers 1 --test
python -B cpp/preempt/build.py --workers 4 --debug --test
python -B cpp/preempt/measure.py --rounds 5
```

The [test](test.cpp) runs 12 never-ending startup callbacks, including empty loops, on a single worker. It checks nested calls, timers, restart and exception rethrows across switches. It also blocks a service and a timer concurrently. One run printed the following line. The last two counts vary with scheduling.

```text
PASS 12 startup loops, nested calls, restart, exception TLS, stuck service and timer, 14 total destructors, 12 cleanups, 206 preemptions, 37 parks
```

**Plugin authors** select the entry point and files to instrument. This example instruments just the workload. For your own application, supply `--plugin` once per source or project header that contains loops. The entry point may itself be a plugin source. Keep polling Core or Host.

```powershell
python -B cpp/preempt/build.py --entry cpp/preempt/bench.cpp --plugin cpp/preempt/workload.cpp --unwind --workers 4 --quantum 250
.\target\ftlc\preempt\rutis-preempt.exe 80 80 1
```

The arguments are the number of busy plugins, how many must start before sampling, and their individual target duty cycle. Omitting the source list for a custom entry produces `specify the source path(s) to instrument with --plugin`. The compiler lists inserted checks with `schedule` for scheduling only and `unwind` for checks that may raise cancellation. Check the log for the intended loops. Constant evaluation functions, computed jumps, recursion without loops and unselected files have no guaranteed checks.

## Scheduling, resources and limits

- The [compiler patch](compiler.py) modifies FTLC's statement parser in a private source tree. It adds an ordinary AST [call](poll.inc) on loop entry and before named `goto` jumps, reusing C++ exception cleanup. Plugins can write ordinary `for (;;) {}` loops. This implements safe-point preemption. [Go 1.14 asynchronous preemption](https://go.dev/doc/go1.14#runtime) uses a different mechanism.
- The [scheduler](fibers.cpp) calls [CreateFiberEx](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-createfiberex) with a 16 KiB initial stack commit and 1 MiB reservation. Started coroutines stay on their original worker. Each worker caches one spare stack. Switching preserves FTLC exception state. Other `thread_local` data remains shared on that thread, and plugin globals are shared within the process.
- Defaults are four on-demand workers and a 250 µs target slice. Clock reads adapt from once per check to once per 1,024 checks based on the last interval. The scheduler alternates fresh jobs with suspended stacks and parks callers waiting for the owner or nested services. Calls within one generation stay serial. There is no hard timing guarantee.
- `Plugin::native_cpu_percent` is available in this build. Zero is unlimited. Values from 1 to 100 set an approximate duty cycle by delaying the next slice based on elapsed wall time. Other values raise `invalid native CPU percentage`. The scheduler cannot enforce CPU use inside a blocking system call or library.
- Scheduling alone is the default. Stuck callbacks must return before cleanup. The regression entry enables `--unwind`, allowing eligible checks to throw `plugin cancelled`. Only enable this for audited exception paths. Directly declared `noexcept` functions only schedule. An enclosing `noexcept` boundary can still terminate the process. Catching and swallowing cancellation can prevent unwind. The scheduler does not forcibly cancel cleanup.
- Uninstrumented code, blocking system calls and native locks can still pin workers. In particular, a fiber can yield holding a lock that the next fiber on that worker then blocks on. Failure to allocate a fiber stack falls back to running on a worker. This is trusted in-process code without sandboxing or crash isolation.

## Measurements and reproduction

Windows 11 x64, Intel Core Ultra X7 358H, 16 logical processors. [measure.py](measure.py) rotates the order over five rounds and reports medians of individual run statistics. Each case runs in a fresh below-normal-priority process. All builds compile the full Rutis C++ library sources, [workload](workload.cpp) and [test entry](bench.cpp) using `-O3 -j4 --cache=off`. The stock pool allows 64 threads. A control changes only that limit to four. The fiber build uses up to four workers with cancellation unwind enabled.

| Scheduler | Busy loops entered / requested | Calls/s | P50 µs | P99 µs | Load cores | Active cores | Working set MiB | Private commit MiB |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Threads 64 | 0/0 | 137,173 | 6.1 | 17.4 | 0.00 | 0.78 | 6.16 | 29.95 |
| Fibers 4 | 0/0 | 127,500 | 7.1 | 18.4 | 0.00 | 0.78 | 6.14 | 30.11 |
| Threads 64 | 16/16 | 124,449 | 5.8 | 15.1 | 14.45 | 14.57 | 6.93 | 97.48 |
| Threads 4 | 4/16 | 0 | — | — | 3.97 | 3.99 | 5.46 | 38.47 |
| Fibers 4 | 16/16 | 9,814 | 87.1 | 254.7 | 3.97 | 4.02 | 5.65 | 39.08 |
| Threads 64 | 64/80 | 0 | — | — | 14.89 | 14.77 | 8.51 | 291.36 |
| Threads 4 | 4/80 | 0 | — | — | 3.95 | 4.00 | 5.67 | 38.46 |
| Fibers 4 | 80/80 | 10,940 | 85.4 | 244.6 | 3.93 | 4.06 | 6.24 | 41.09 |
| Fibers 4 · 1% | 80/80 | 94,791 | 9.5 | 66.4 | 1.14 | 2.77 | 6.82 | 41.08 |
Warm up with 50 calls. After the busy plugins enter, the owner sleeps for 850 ms to sample background load and then repeatedly calls an independent plugin's synchronous `ping` for 400 ms. A timeout ends the window. Blank latencies mean the first call failed with `native call timed out` in all five trials. CPU cores measure process kernel plus user time divided by elapsed time, including scheduling overhead. Short periodic wakeups give noisy CPU accounting. The 1% case ranged from 0.70 to 1.30 background cores. Memory is sampled after calls. Working set and private commit are distinct.

The benchmark spins on an atomic read without voluntary yields. The harness releases the stock loops after measurement. The fiber build leaves that flag untouched. All 80 destructors and disposers ran, with a median 0.62 ms from disposal request to completion without throttling. The separate regression uses genuinely unconditional loops. Only the busy plugins have the optional 1% setting. Applying it to useful computation can extend completion time.

| Full application build | Wall ms | CPU ms | Peak working set MiB | Peak commit MiB | EXE MiB |
|---|---:|---:|---:|---:|---:|
| Stock | 687.8 | 1859.4 | 427.4 | 585.7 | 2.684 |
| Fibers | 682.7 | 1937.5 | 429.9 | 617.1 | 2.705 |
Build results exclude bootstrapping the custom compiler. The wall-time difference is below 1% and does not establish a speedup. With no background loops, a 40-million-iteration integer method returned the same checksum and took 53.80 ms vs 55.10 ms. Lightweight call throughput fell by about 7.1%. Raw records include each run's maximum latency, preemption rate, CPU use, build costs and source hashes.
