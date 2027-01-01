# FTLC I/O, locks and library calls on one worker

[中文](extended.md) · [Raw data](extended-measurements.json) · [Earlier automatic scheduler](auto.en.md)

This page records the previous implementation. Current `--auto` builds include [automatic isolation of DLL imports, file prefetch and adaptive scheduling](adaptive.en.md). `measure_extended.py` still compares the two versions described here.

This experiment targets Windows x64 and FTLC 0.4.27. The tests load workload plugins into the actual Rutis C++ Core and exercise its lifecycle and service calls. They use no Rust host, business CLI or remote device.

## What developers see

**Host developers** follow the [toolchain instructions](README.en.md) and run these commands at the repository root. The builder applies [source changes](extended_compiler.py) to a private FTLC tree and produces `target/ftlc/preempt/extended/auto/async/ftlc-preempt.exe`. Regular CMake and resident hot reload builds keep their existing paths.

```powershell
python -B cpp/preempt/build.py --auto --workers 1 --spares 0 --entry cpp/preempt/extended_checks.cpp
.\target\ftlc\preempt\rutis-preempt.exe .\target\ftlc\preempt\scratch.bin
python -B cpp/preempt/measure_extended.py --rounds 3
```

The second command creates or truncates the scratch file. A successful run prints

```text
PASS pipe EOF, shared cursor, append, handle reuse, refusal, foreign errors, 12 cancellations, shared accept, saturated queue, recursive ownership
```

The [measurement script](measure_extended.py) writes build metrics, individual runs, source hashes and medians to `target/ftlc/preempt/extended-measurements.json`. A failed recovery check after releasing the workload exits with status 1 and prints `recovery`. A lifecycle timeout prints `lifecycle stalled`.

**Plugin authors** can keep synchronous C++ call sites. For opaque libraries, use this form only when the call can run on another thread and all arguments remain live until it returns.

```cpp
int result = 0;
rutis::blocking([&] { result = vendor_call(); });
```

The result is available on return. Exceptions propagate to the calling fiber. Withdrawal from the queue throws `plugin cancelled`. Failed submission throws `foreign dispatch unavailable`. Outside managed jobs, this runs on the caller. Keep thread-local state, lock ownership and UI thread requirements in mind.

## Implementation and limits

- The [FTLC Windows runtime](extended_runtime.inc) creates a local, single-instance, overlapped [named pipe](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-createnamedpipea) pair for ordinary `pipe()`. The [scheduler](extended.inc) waits for completion events. Cancellation keeps buffers and OVERLAPPED storage alive through completion. Native `CreatePipe`, inherited synchronous pipes and direct synchronous `ReadFile/WriteFile` imports use system threads for compatibility.
- A descriptor caches a reopened asynchronous file handle until close or replacement. Per-handle serialization covers cursor fetch, transfer and commit for `dup`, `lseek`, EOF and append. Four successful transfers give other fibers a scheduling turn. Already completed requests bypass wait registration. A failed reopen uses background synchronous I/O. File open, first reopen, metadata operations, flushing and error cleanup can still take time. Avoid concurrent close and external cursor changes while a request is outstanding.
- FTLC name resolution uses [GetAddrInfoExW](https://learn.microsoft.com/en-us/windows/win32/api/ws2tcpip/nf-ws2tcpip-getaddrinfoexw). Blocking `connect/accept` use [WSAEventSelect](https://learn.microsoft.com/en-us/windows/win32/api/winsock2/nf-winsock2-wsaeventselect). Waiters share a socket in turn and restore its mode. Close the socket after cancelling a connection. Existing nonblocking sockets and the dedicated Rutis remote transport threads keep their original implementations.
- FTLC C++ and pthread mutexes yield on contention. Direct Windows SRW locks, critical sections and mutex handles passed to `WaitForSingleObject` attempt acquisition on their original lane. Adapted releases wake parked fibers. A 12 ms recheck handles releases outside the adapters. Recursive ownership distinguishes fibers. Use the same address or handle and paired acquire/release calls. Duplicated kernel handles, transfers of initial ownership, multiple-object waits and arbitrary condition variables are outside this coverage. Cancellation cannot grant a lock or fix a deadlock.
- The compiler matches direct DLL imports by module, export, arity and widths. It adapts `winsqlite3.dll` calls to `sqlite3_exec` without an explicit callback and `sqlite3_step`. Use [connections that can change threads](https://www.sqlite.org/threadsafe.html), avoid concurrent use of one connection and avoid thread-affine callbacks. Up to two system pool tasks share one FIFO queue. Queued jobs can be withdrawn. A running library operation must return or use library-specific interruption. The long query uses `sqlite3_interrupt`. Two permanent blockers can stall subsequent foreign work and shutdown. Unknown DLLs, indirect calls and private system calls within libraries have no general interception guarantee.

## Method

The [main benchmark](extended_bench.cpp) warms up an independent `fast.ping` service, measures its first response, observes the background workload alone for 350 ms and issues calls continuously for 400 ms. After a first-call timeout it skips throughput sampling. The owner releases all blockers, checks completion and verifies service recovery. Each case runs in a fresh process three times with alternating builds. Tables show medians of per-run statistics. CPU is whole-process logical cores. Thread counts are snapshots during load. The long query and compute control use the [earlier harness](async_bench.cpp) without thread snapshots.

## Service and process results

| Workload | Previous P99 µs | New P99 µs | New calls/s | Load cores | Busy cores | WS MiB | Private MiB | Threads |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Idle | 21.0 | 21.3 | 123531 | 0.00 | 0.78 | 6.60 | 26.13 | 6 |
| Pipe read ×64 | timeout | 20.1 | 125452 | 0.00 | 0.86 | 7.56 | 28.16 | 6 |
| Pipe write 256 KiB | timeout | 20.9 | 126901 | 0.00 | 0.90 | 6.82 | 26.17 | 6 |
| Raw pipes ×8 | timeout | 23.0 | 114129 | 0.00 | 0.82 | 6.72 | 26.66 | 8 |
| Accept | timeout | 19.5 | 125610 | 0.00 | 0.74 | 7.00 | 26.20 | 6 |
| SRW ×64 | timeout | 20.6 | 121347 | 0.00 | 0.82 | 7.21 | 28.10 | 6 |
| Critical section ×16 | timeout | 20.8 | 119859 | 0.00 | 0.90 | 6.76 | 26.63 | 6 |
| Mutex ×16 | timeout | 20.4 | 122299 | 0.00 | 0.86 | 6.77 | 26.63 | 6 |
| SQLite lock ×8 | timeout | 19.8 | 125121 | 0.00 | 0.94 | 8.14 | 27.34 | 8 |
| SQLite query | timeout | 20.3 | 133506 | 0.98 | 1.88 | 7.12 | 26.46 | — |
| 64 KiB round trip | 312.4 | 55.2 | 41875 | 1.03 | 1.05 | 6.23 | 26.16 | 6 |
| 16 MiB sweeps | 351.1 | 272.8 | 6893 | 0.98 | 0.98 | 6.08 | 26.16 | 6 |
| Resolve localhost | 408.4 | 102.6 | 77422 | 1.38 | 1.80 | 9.70 | 27.92 | 12 |
| Loopback dial + I/O | 766.1 | 663.8 | 5341 | 0.98 | 1.02 | 6.32 | 26.45 | 8 |
| Compute | 1399.7 | 1406.7 | 957 | 1.03 | 1.01 | 5.46 | 26.16 | — |

## Background work without service traffic

| Workload | Previous/s | New/s | Change |
|---|---:|---:|---:|
| 64 KiB round trip | 142242 | 95412 | -32.9% |
| 16 MiB sweeps | 231 | 225 | -2.5% |
| Resolve localhost | 10489 | 4600 | -56.1% |
| Loopback dial + I/O | 3996 | 2281 | -42.9% |

## Full application build

| Metric | Previous | New |
|---|---:|---:|
| Wall ms | 673.71 | 686.05 |
| CPU ms | 1968.75 | 1875.00 |
| Peak WS MiB | 444.52 | 445.16 |
| Peak commit MiB | 657.18 | 618.45 |
| EXE MiB | 3.32 | 3.35 |

Windows 11 x64, 16 logical processors, FTLC 0.4.27, `-O3 -j4 --cache=off`. The application build compiles all `cpp/src/*.cpp` with the benchmark replacing main, includes scheduling and linking, and excludes compiler bootstrap. Three observations cannot establish significance for small changes.

## Interpretation

- Both builds use one Rutis worker and zero spares. The previous version hit its roughly one-second service timeout in 27 of 45 runs. All 45 new runs responded. In each of the raw pipe and exclusive SQLite lock cases, two of eight foreign jobs could run and six queued. Process threads rose from six to eight. After releasing the database lock, the median time for all eight writes to commit increased from 81.5 to 121.4 ms. Queuing does not guarantee faster foreign work.
- Load and busy cores measure process CPU without and with continuous service traffic. Values rounded to zero reflect short windows and CPU counter granularity. The SQLite query still consumes roughly one core. The resolver loop consumes more system threads, CPU and memory. DNS throughput uses `localhost`. Each FTLC Windows `socketpair` iteration establishes a loopback TCP connection, accepts, transfers one byte and closes both endpoints.
- Both file loops verify all bytes. One repeatedly overwrites the same block. The other writes 64 blocks of 256 KiB, then reads 16 MiB from the beginning. The unit is a complete cycle. Neither forces a disk flush. All 468,256 `ERROR_IO_PENDING` submissions across six runs completed before the immediate check, with zero `disk_waits`. These results describe a hot cache.
- Regression checks include 105 configuration cases, architecture, promises, native example, lifecycle, preemption and unwinding. Ten extended runs covered 120 pipe and accept cancellations, shared offsets, reopen, same-thread recursive ownership, shared accept, SQLite statements, independent I/O and queue withdrawal under saturation.

## First sequential read and additional checks

```powershell
python -B cpp/preempt/measure_first_read.py --dns
```

The [additional script](measure_first_read.py) writes to `target/ftlc/preempt/first-read-measurements.json` by default. Omit `--dns` to skip one external lookup. Failures can print `readback mismatch` or `DNS failed`. See [raw samples](first-read-measurements.json).

An unbuffered write-through fixture creates a new 64 MiB file outside the timed window. A plugin then uses a normal read-only descriptor, reads sequentially in 64 KiB blocks through EOF and checks every byte while another service receives continuous traffic. In each new run, 1,021 of 1,025 reads reached wait registration. This reduces the effect of the file cache. Device caches still apply. The table gives three-run medians.

| Metric | Previous | New |
|---|---:|---:|
| Read and verify ms | 34.35 | 98.60 |
| Peer service calls during the read | 177 | 9,929 |
| Peer P99 µs | 528.8 | 33.4 |
| WS MiB | 6.50 | 6.88 |
| Private MiB | 27.05 | 27.35 |

The measurement window depends on read duration, so the call count ratio is not a throughput ratio. Service tail latency fell while the file task took about 2.9 times as long. A separate test completed 10,240 exchanges on 256 TCP connections and 128 event waits, with zero outstanding operations at exit. A single system lookup of `example.com` completed successfully through the asynchronous wait path.
