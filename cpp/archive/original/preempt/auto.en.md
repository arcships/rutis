# FTLC automatic scheduling and asynchronous I/O

[中文](auto.md) · [Raw measurements](auto-measurements.json) · [Previous manual experiment](async.en.md)

This page records the first automatic build. `measure_auto.py` still builds that baseline. The current `build.py --auto` includes [extended I/O and lock waits](extended.en.md) and builds the compiler under `target/ftlc/preempt/extended/auto/async`.

Windows x64, FTLC 0.4.27. The `--auto` build option enables this experiment in Rutis Core. The original `--async` mode is still available for comparisons. Regular FTLC, CMake, resident compilation and hot reload retain their existing build paths.

## What developers see

**Host developers** run these commands from the repository root with the [existing FTLC prerequisites](README.en.md). The build creates a separate compiler under `target/ftlc/preempt/auto/async`.

```powershell
python -B cpp/preempt/build.py --auto --workers 1 --spares 0 --test
python -B cpp/preempt/build.py --auto --workers 1 --spares 0 --entry cpp/preempt/io_bench.cpp
.\target\ftlc\preempt\rutis-preempt.exe tcp 128 1
python -B cpp/preempt/measure_auto.py --rounds 3
```

The last command writes `target/ftlc/preempt/auto-measurements.json`. Two regression checks print the following lines.

```text
PASS pread/pwrite offsets and EOF, nonblocking recv, event and socket timeouts, peer EOF, 12 cancellations
PASS 30 automatic migrations with affinity checks
```

**Plugin authors** write ordinary C++ functions and call `read`, `write`, `recv` and `send`. Use `--source` to add translation units. Automatic builds omit `Plugin::native_migratable`. Combining automatic mode with previous marker options produces this diagnostic.

```text
build.py: error: --auto takes ordinary --source units, without --compute or --plugin
```

```powershell
python -B cpp/preempt/build.py --auto --workers 1 --spares 0 --entry cpp/preempt/async_bench.cpp --source cpp/preempt/compute.cpp
.\target\ftlc\preempt\rutis-preempt.exe compute
```

The audit for this example includes the following lines. The front end introduces checks first. The final `rutis async` linker entry identifies the selected code range.

```text
rutis leaf crunch eligible=1
rutis async crunch 63 bytes
```

## Inference and limits

- The [compiler](auto_compiler.py) excludes the host's `cpp/src`, `cpp/include` and scheduler implementation. It initially adds checks to loops in project source and headers, preserves candidate function boundaries, then examines optimized IR. Only leaf functions without other calls, TLS accesses or unsupported system operations that pass x64 backend checks lose ordinary polls. Throwing cancellation checks remain. The PE table holds 256 ranges. Other loops keep their polls. If final machine code gains an unexpected backend call, the build stops.
- A callback starts eligible to migrate. The compiler inserts affinity barriers at detected user TLS, direct foreign imports, selected threading APIs and raw function pointer paths. This pins the rest of the invocation. Ordinary FTLC mutexes and interrupt frames pin temporarily. Exception slots travel with the fiber. Only suspended, published stacks can be stolen. This relies on visible code and runtime checks. It cannot prove that arbitrary assembly, opaque libraries or TLS pointers passed as data are thread-independent.
- The [Windows runtime](io_hooks.inc) uses overlapped [WSARecv](https://learn.microsoft.com/en-us/windows/win32/api/winsock2/nf-winsock2-wsarecv) and [WSASend](https://learn.microsoft.com/en-us/windows/win32/api/winsock2/nf-winsock2-wsasend) for ordinary blocking socket operations on FTLC descriptors. Nonblocking descriptors, special message flags and explicit destination addresses keep their existing behavior. File `pread/pwrite` use a [separate overlapped handle](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-reopenfile) to preserve the original file position, falling back if reopening fails. Handle creation and some storage driver operations can still run synchronously.
- [Completion delivery](io.inc) uses [one-shot Windows registered waits](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-registerwaitforsingleobject). Direct imports of `WaitForSingleObject` take this path for event handles with nonzero waits. Native mutex acquisition stays on the caller. After [CancelIoEx](https://learn.microsoft.com/en-us/windows/win32/api/ioapiset/nf-ioapiset-cancelioex), buffers stay live until completion. Registration failure requests cancellation and drains synchronously.
- Arbitrary calls inside DLLs, raw Winsock imports, synchronous pipes, sequential disk access, connection establishment, DNS and native lock waits can still block a worker and exhaust spares. Windows also supplies thread-pool threads. Zero spares describes Rutis compensation workers only.

## Three-round comparison

Intel Core Ultra X7 358H, 16 logical processors, Windows 11 x64. [measure_auto.py](measure_auto.py) runs [io_bench.cpp](io_bench.cpp) with the real Rutis Core in fresh processes. Each value is the median of three per-run statistics. Each row identifies the mode, wait kind, concurrent plugins and echoes per connection. The legacy manual scheduler allows one worker plus four spares. Auto and parallel use one and four workers respectively with compensation disabled.

After 50 warmup calls, plugins wait for data or Windows events. The first request to a separate service is timed separately. Only five callbacks can enter the saturated control. After 350 ms without requests, the harness calls the independent service continuously for 400 ms. P99, throughput and CPU cores cover this last window. Memory and process-wide thread counts are sampled before releasing waiters. The TCP workload uses FTLC socket pairs over loopback and verifies every echoed byte. Service throughput and network echo throughput are measured separately.

| Configuration | Entered | First ms | P99 µs | Calls/s | Threads | Spares | WS MiB | Private MiB | CPU cores | Timeouts |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| legacy/tcp/0/1 | 0 | 0.007 | 19.2 | 128591 | 6 | 0 | 6.18 | 26.07 | 0.86 | 0/3 |
| auto/tcp/0/1 | 0 | 0.007 | 21.8 | 128569 | 6 | 0 | 6.20 | 26.07 | 0.98 | 0/3 |
| legacy/tcp/1/1 | 1 | 6.481 | 21.5 | 129661 | 7 | 1 | 6.64 | 34.37 | 0.86 | 0/3 |
| auto/tcp/1/1 | 1 | 0.015 | 20.0 | 124397 | 6 | 0 | 6.59 | 26.14 | 0.86 | 0/3 |
| legacy/event/5/1 | 5 | 1002.281 | — | 0 | 10 | 4 | 5.54 | 47.05 | — | 3/3 |
| auto/event/5/1 | 5 | 0.017 | 19.6 | 125056 | 5 | 0 | 6.22 | 26.13 | 0.94 | 0/3 |
| legacy/tcp/128/1 | 5 | 1004.895 | — | 0 | 10 | 4 | 6.61 | 47.21 | — | 3/3 |
| auto/tcp/128/1 | 128 | 0.026 | 20.3 | 127396 | 6 | 0 | 8.13 | 30.23 | 0.86 | 0/3 |
| auto/event/128/1 | 128 | 0.021 | 21.8 | 118959 | 6 | 0 | 7.59 | 30.09 | 0.74 | 0/3 |
| auto/tcp/256/40 | 256 | 0.012 | 19.7 | 128531 | 6 | 0 | 9.55 | 34.37 | 0.78 | 0/3 |
| parallel/tcp/256/40 | 256 | 0.030 | 25.8 | 98517 | 9 | 0 | 9.70 | 47.29 | 2.03 | 0/3 |

- Each 256-connection run completes 10,240 echoes and submits 20,480 overlapped operations. Echo time is 221.9 ms on one worker and 204.3 ms on four workers, with 6653 stack migrations on four workers. No requests remain pending. The single-worker process holds 1095 handles before release and 71 after closing the sockets.
- The scheduler remembers queues containing only pending I/O until completion, cancellation, expiry or publication of another stack. The [intermediate build before the queue optimization](auto-before-queue.json) handled about 29,402 independent service calls/s with 256 waiters. The final build handled 128531. Candidate loop inlining changed between these runs as well.
- The [compute fixture](compute.cpp) contains no scheduling attributes. The one-worker runs with one and sixteen CPU tasks recorded 4398 asynchronous interrupts combined, zero polls and zero spares. Service P99 was 1353.9 and 1459.2 microseconds respectively. All checksums passed.
- The separate [migration regression](auto_migration.cpp) blocks the first worker on a native lock and allows one spare. All 30 runs passed cross-thread rethrow and preserved affinity for mutex holders, TLS and foreign access. The median of 7.282 ms includes detection and thread creation. The [I/O checks](io_checks.cpp) cover timeouts, nonblocking behavior, cancellation, file offsets and EOF.

The following measurements cover compiling and linking the complete C++ library and the same I/O benchmark with FTLC -O3 -j4 --cache=off. They exclude bootstrapping the private compiler.

| Mode | Wall ms | CPU ms | Peak WS MiB | Peak commit MiB | EXE MiB |
|---|---:|---:|---:|---:|---:|
| legacy | 657.3 | 1921.9 | 434.7 | 588.6 | 3.274 |
| auto | 662.4 | 1812.5 | 435.3 | 591.1 | 3.282 |
| parallel | 668.2 | 1921.9 | 434.8 | 589.2 | 3.284 |
