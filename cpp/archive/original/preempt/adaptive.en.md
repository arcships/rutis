# FTLC scheduling and foreign calls on a single worker

This report covers the previous policy, available via `--auto --foreign-mode queued`. See [runtime detection of sporadic blocking](learning.en.md) for the current default.

[中文](adaptive.md) · [Raw samples](adaptive-measurements.json) · [Previous version](extended.en.md)

## What developers see

**Plugin authors** call imported functions normally. The example comes from the [fixture](vendor_probe.c), compiled separately with GCC. Its implementation calls `WaitForSingleObject`. Neither the plugin nor the DLL needs `rutis::blocking` or a list of blocking functions.

```cpp
extern "C" __attribute__((import_module("rutis-fixture.dll"),import_name("vendor_wait")))
int wait_inside(void*,unsigned,unsigned*);
```

The `--auto` build audit includes the lines below. The second comes from a separately distributed SQLite binary.

```text
rutis isolated rutis-fixture.dll!vendor_wait
rutis isolated libsqlite3-0.dll!sqlite3_exec
```

**Host developers** use the [existing toolchain](README.en.md) on Windows x64. Tests also require MinGW GCC with `libsqlite3-0.dll` in the same bin directory. Run from the repository root.

```powershell
python -B cpp/preempt/build.py --auto --workers 1 --spares 0 --test
python -B cpp/preempt/measure_adaptive.py --rounds 5
```

The default report is `target/ftlc/preempt/adaptive-measurements.json`. It records the OS, toolchain, DLL hashes and source digests. Missing SQLite produces `RuntimeError: Expected libsqlite3-0.dll beside the MinGW C compiler`.

- Add `--thread-bound vendor.dll` for each third-party DLL that requires caller identity. Such calls can still block the worker. Omitting `--auto` produces `build.py: error: --thread-bound requires --auto`.
- Name caching defaults to off. Use `--dns-cache-ms 100` when brief reuse is acceptable. An invalid range produces `build.py: error: --dns-cache-ms needs --auto and 0..60000 ms`.

## Scope of isolation

The [compiler patch](foreign_compiler.py) identifies direct plugin imports from named DLLs after parallel lowering and before inlining. It saves arguments at the Win64 call boundary and generates an adapter for native registers and stack slots. The [runtime](extended.inc) executes it through the system thread pool. The calling fiber keeps its stack and arguments alive, then receives the return value and Win32 LastError. Unmanaged calls stay on the caller. Tests check actual thread identity, twelve mixed arguments, floating point, 64-bit integers, pointer writes, zero arguments, void results and LastError. SQLite contention uses an exclusive transaction and checks the committed row count.

- Fixed FTLC numeric and pointer signatures, including void results, support up to 128 parameters for generic imports. Selected system modules and winsqlite3 retain their existing paths. This moves the entire imported call. Host internals, dynamically resolved pointers, statically linked third-party code and individual call sites within a DLL have no general interception.
- At most two foreign jobs run concurrently on the system pool. Blocking within a library still occupies an OS thread. Two permanent blockers stall later foreign calls. Depending on a later queued job to finish can deadlock. Generic calls have no universal cancellation result and must wait for library return. Submission failure falls back to the caller to preserve native semantics. Exceptions must not cross the native boundary.
- A function signature cannot express arbitrary TLS use, thread affinity, callback reentrancy or lock ownership requirements. Keep affected DLLs on their original thread. Short imports also incur dispatch overhead.

## Method

The [runner](measure_adaptive.py) uses the same real C++ Core, plugin lifecycle, compiler flags, one worker and zero spares. The benchmark replaces main and compiles the remaining `cpp/src` sources. Five rounds rotate three builds in separate processes. The synchronous control keeps the original scheduler with synchronous sequential file I/O, resolution, dialing and unknown imports. Existing socket transfers remain asynchronous. The second build uses the earlier event waits. The new build defaults to uncached resolution.

- After 50 warmup calls the harness observes background throughput alone for 350 ms. It then measures 400 ms of continuous `fast.ping` traffic alongside the background load. Timeout means the first request took about one second without a response. Tables show medians of individual rounds, with maxima retained in the data. Sampling windows affect results.
- The 64 KiB loop overwrites and verifies one block. The 16 MiB sweep writes 64 blocks then reads and verifies them. Both benefit from file caching. Resolution uses localhost. FTLC implements socketpair on Windows using loopback TCP, so the dial case includes setup, listen, connect, data transfer and teardown. A trivial DLL call returning a constant measures dispatch overhead.
- First reads use new 64 MiB fixtures prepared with unbuffered write-through I/O outside the timing window. A normal descriptor reads sequentially through EOF with byte verification and continuous peer traffic. For consecutive read-only requests a system pool task may issue a 4 MiB [prefetch hint](https://learn.microsoft.com/en-us/windows/win32/api/memoryapi/nf-memoryapi-prefetchvirtualmemory), with at most one in progress. This can read extra data into the OS cache. Ordinary reads still supply the actual data. Process working set excludes some system cache costs.
- A descriptor reuses a manual-reset event with one outstanding transfer per cursor. Already signaled events bypass wait registration. Queued calls shorten the processing burst to about 32 µs. Longer waits still park the fiber. Optional DNS caching stores only the last complete positive result per worker with name, address family and expiry checks.

## Throughput and service latency

Each cell shows the synchronous control, previous asynchronous build and new build in that order. Rates count complete cycles per second.

| Workload | Alone | With peer traffic | Peer P99 µs |
|---|---:|---:|---:|
| 64 KiB | 93359 / 65995 / 80647 | 97560 / 65309 / 73912 | 476.6 / 97.3 / 112.5 |
| 16 MiB | 82 / 128 / 143 | 102 / 102 / 115 | 977.6 / 814.3 / 214.8 |
| DNS | 6563 / 1501 / 1608 | 4804 / 1567 / 1858 | 1437.5 / 213.9 / 198.5 |
| Loopback TCP | 1353 / 1096 / 1344 | 1842 / 1074 / 1298 | 1264.1 / 917.7 / 1339.0 |
| Constant DLL call | 111490247 / 117865213 / 54676 | 110041929 / 107553921 / 56935 | 545.1 / 745.7 / 104.8 |

The separate 100 ms cache run reached 7979099 calls/s on repeated names. Its median hit count was 5857050 out of 5857058. These are application calls including cached answers.

| Metric | Synchronous control | Previous async | New |
|---|---:|---:|---:|
| Idle P99 µs | 53.3 | 58.2 | 51.4 |
| First read ms | 50.88 | 141.09 | 29.74 |
| First read peer P99 µs | 686.1 | 61.8 | 72.5 |
| DLL wait ×8 peer P99 µs | timeout | timeout | 60.9 |
| SQLite lock ×8 peer P99 µs | timeout | timeout | 33.4 |
| Full build ms | 1461.5 | 1555.7 | 1576.7 |
| Build peak WS MiB | 445.0 | 447.0 | 449.1 |

## New build process costs

| Workload | Peer calls/s | Load cores | Busy cores | WS MiB | Private MiB | Threads |
|---|---:|---:|---:|---:|---:|---:|
| idle | 74752 | 0.00 | 0.86 | 6.70 | 26.21 | 6 |
| disk | 24827 | 0.98 | 1.11 | 6.32 | 26.24 | 6 |
| stream | 14535 | 0.98 | 1.02 | 6.41 | 26.31 | 6 |
| connect | 2585 | 1.03 | 0.98 | 6.44 | 26.38 | 7 |
| dns | 45693 | 1.21 | 1.80 | 9.65 | 27.97 | 12 |
| vendor | 55225 | 0.00 | 0.74 | 6.55 | 26.76 | 8 |
| sql | 85921 | 0.00 | 0.74 | 8.28 | 27.43 | 8 |
| vendor_fast | 56667 | 0.45 | 1.17 | 6.58 | 26.73 | 9 |

CPU measures process logical cores over the relevant interval. A rounded zero may reflect timer resolution. Thread counts are process snapshots including main, monitor, system and library threads. System threads serving foreign work contribute to the process cost. First reads do not collect thread snapshots.

## Checks and limitations

- Five rounds produced 140 valid records and 15 full builds. Windows 11 x64, 16 logical processors, FTLC 0.4.27, `-O3 -j4 --cache=off`. Application builds include linking and exclude compiler bootstrap and the GCC fixture build.
- All eight jobs waiting inside the independent DLL used different threads from their callers. Each round dispatched 40 calls including argument and error checks. The unmodified `libsqlite3-0.dll` test admitted two calls and queued six. In these two cases all ten new runs responded on time. Each of the other builds timed out ten times. All Rutis spare counts were zero.
- The opt-out kept short calls on the caller. Additional checks included ten extended runs, ten lifecycle runs, 105 configuration cases and exception unwinding. Another 10,240 exchanges across 256 TCP connections and 128 event waits left no pending operations.
- The workstation was busy, reaching 100% observed CPU usage. During the original fifth round, the earlier async build reported `case connect error 98` with 15,424 observed loopback TIME_WAIT connections against 16,384 dynamic ports. We retained four complete rounds and the interruption record, added a port headroom check and reran the entire fifth round using the same binaries. No OS settings changed. See `interrupted` and `port_samples` in the raw data. Small median differences under this variability do not demonstrate a speed advantage.

## Paired check on the same executables

After the main run, [three more rounds](adaptive-paired.json) alternated the synchronous control and new build. Run `python -B cpp/preempt/measure_paired.py` after the main script. The report includes binary hashes and machine-wide CPU from GetSystemTimes over each process lifetime, including setup. The idle probes sample the workstation for 500 ms before each round. All rates and P99 values below are medians, shown as control / new.

| Workload | Alone per second | With peer per second | Peer P99 µs | Machine CPU % |
|---|---:|---:|---:|---:|
| disk | 138839 / 107925 | 141411 / 98044 | 316.9 / 76.7 | 52.7 / 57.3 |
| stream | 171 / 168 | 172 / 162 | 375.5 / 116.7 | 49.4 / 51.8 |
| connect | 2909 / 2932 | 2789 / 2812 | 923.4 / 629.4 | 61.0 / 44.1 |
| dns | 9345 / 3191 | 8919 / 2902 | 485.1 / 146.0 | 51.1 / 52.2 |
| first | — | — | 507.3 / 67.3 | 66.7 / 62.5 |

The 64 MiB first read took 37.37 ms on the control and 28.43 ms on the new build. The latter issued 16 read hints and reused its event 1,024 times. It served more requests during the read and consumed more CPU, about 1.10 versus 0.44 process cores in this short sample. The 16 MiB sweep reached 98% of isolated control throughput. Small-block and uncached resolver throughput remained at 78% and 34%. TCP rates were close in this check, but machine loads differed and the five-round mixed results remained below the control.

Dispatching every short DLL call incurs a large cost. A constant-returning import dropped from about 111 million to 55 thousand calls per second in the five-round comparison. The isolation policy favors keeping the worker available during a potentially blocking operation. It cannot infer that a function will always finish quickly.
