# Reclaiming large graphs in Rutis

[中文](embedded-drain.md) · [Build](../embedded.en.md) · [Previous baseline](embedded-slices.en.md)

> Historical experiment. To replay these steps, [restore the snapshot](../archive/README.en.md). See the [current scope](../../docs/design-cpp-transition-2026-12-31.en.md) for the maintained features.

We modified and rebuilt CPython 3.14.10 and the V8 in Microsoft libnode 26.15.0 on one Windows x64 machine. With ten million records per heap, the longest continuous owner turn at disconnection fell from 637.7 ms to 22.6 ms. Peak working set fell by 522.4 MiB. **There is no hard pause bound.** With very dense weak observers the commit can still take over 100 ms. Use separate processes for plugins with strict worst-case latency requirements.

## Measurements

The [test](../archive/original/tests/embedded_drain.py) creates a Python dictionary and a JavaScript object that reference each other. Python holds N three-element lists and JS holds N ordinary objects. Python adds W empty sets with weak observers. JS samples W rows with both WeakRef and FinalizationRegistry. Each test has one cross-runtime cycle and N records per heap. W is 16,384 at one million and 65,536 at ten million. The plugins use humanize 4.12.1 and crc32c 2.9.post0 from PyPI and semver 7.7.2 and @node-rs/crc32 1.10.6 from npm for formatting, version lookup and CRC checks. Plugin code creates the graph and callback workload.

Each previous build case ran once. For the new build each entry is the median of three runs, including the median of per-run maxima in the pause table. Units are ms and MiB. Both builds use matching timer hooks. psutil measures the entire host. Peak working set includes construction. CPU is cumulative across threads.

| Per heap | Build | Construct | Last root to both drains | CPU to drains | Through callbacks and disposal | Peak working set | End of observation |
|---|---|---:|---:|---:|---:|---:|---:|
| 1M | Previous | 505 | 883 | 609 | Timeout | 332.0 | 80.3 |
| 1M | Current | 426 | 242 | 94 | 349 | 278.7 | 103.6 |
| 10M | Previous | 7,616 | 6,291 | 5,641 | Timeout | 2,461.9 | 114.9 |
| 10M | Current | 5,151 | 770 | 1,172 | 1,637 | 1,939.5 | 118.4 |

The previous build cleared dead JS targets but delivered no JS registry callbacks within 12 seconds after disconnection. This rules out a speedup estimate for complete cleanup. The new build delivered every callback exactly once with no early release. CPU through completion was 141 ms and 1,984 ms respectively. Completion includes CRC calls and polling at roughly 30 ms intervals. Callback records, weak handles and engine caches are still resident. The previous build had a longer observation window. The final column cannot establish a steady-state difference. Working set after reload in the new build was 99.8 and 89.8 MiB.

| Per heap | Build | V8 trial | Python trial | Drain including synchronous work | V8 GC across run | Python GC across run |
|---|---|---:|---:|---:|---:|---:|
| 1M | Previous | 56.99 | 9.29 | 77.97 | 56.97 | 51.19 |
| 1M | Current | 3.70 | 0.41 | 2.58 | 15.20 | 3.61 |
| 10M | Previous | 376.70 | 400.21 | 637.67 | 376.68 | 532.54 |
| 10M | Current | 33.39 | 1.44 | 22.60 | 84.58 | 8.45 |

Host and engine timers overlap. A busy owner does not imply a process-wide pause. The largest measured events after the final root release in the 10M runs were 22.60, 19.49 and 26.53 ms. The worst V8 event across all phases was 102.05 ms during construction. Joint commit peaked at 0.072 ms. Python disposal took 5,394 batches per run with a worst per-run P95 of 0.297 ms and a maximum of 10.07 ms. There were 512 V8 callback turns per run with a worst P95 of 0.116 ms and a maximum of 2.97 ms. V8 page trimming peaked at 2.42 ms. The single Python CRC round trip during disposal ranged from 0.87 to 9.63 ms. Three samples cannot establish a tail-latency bound.

A separate stress case with 1M records and 1M callbacks per heap ran alongside other regressions. Each heap delivered 1,000,000 callbacks, with zero duplicates or remaining targets. V8 spread callbacks over 7,813 turns. One drain still took 107.42 ms and the residual Python scan took 85.28 ms. Completion took about 1.74 s with a peak of 1,095.7 MiB and a working set of 724.0 MiB while observer records were retained.

## Engine changes and atomic work

- [V8 marking](../archive/original/embedded/native/rutis-trial.inc) seeds eligible object array stores of at least 16,384 slots directly or via fast fields on plain objects. Extra roots only add reachability. A marked watch triggers a retry without extra roots. The exact retry can require synchronous traversal. V8 commits roots, the ephemeron fixed point and dead weak targets at a safepoint.
- [Weak processing](../archive/original/embedded/native/rutis-weak.inc) records up to 2,048 confirmed live weak entries per step, including relocation slots. Uncertain entries go back to the original worklists. [Engine patches](../archive/original/embedded/native/inject.py) cap a cleanup task at 128 holdings. Unfinished work stays on V8's dirty registry list. Large heaps use normal compaction policy, followed by release of up to 16 free regular pages from the current isolate's local pool per turn.
- [CPython](../archive/original/embedded/native/rutis-python.inc) uses 32-bit indices with the count and work queue sharing one word. Private scalar leaves without outgoing bridge edges can skip the table. Normal teardown and owner cancellation process at most 64 blocks per step. Table measurements cover allocated blocks, cursor and directory, excluding allocator overhead, retirement plans and objects. Both flat graphs used 10,440 bytes. A separate test references each dictionary twice to force entries. At 1M and 10M distinct dictionaries the table used 20,025,480 and 200,269,960 bytes. The larger case took 8,850 steps and 4.56 seconds with a 5.59 ms maximum and a 0.037 ms last step. The old layout implies about 56 bytes per entry on x64. The new measurement is about 20.
- Only an exact list actually entering deallocation after untracking can transfer its array. Address and length must still match. Potential bridge paths are dropped before returning to plugin code. Remaining entries are released in groups of at most 2,048 with a limit of 128 empty sets per step. One target may have many callbacks. User code has unbounded duration. Plans support up to 32 lists of at least 4,096 entries and up to 256 urgent entries per list. Other containers, complex cycles, custom traversal, finalization and resurrection can still require synchronous work. Residual collection waits for disposal when no disconnected proxy remains.
- Opted-in interpreters can rotate up to 4,096 older objects per automatic collection during simple-record allocation bursts. References from outside the page remain roots. Paging ends after at most 1,024 pages with a grace period of up to 64 pages after the burst. Cycles spanning pages may wait for a full collection. Explicit and shutdown collections retain their semantics. The [owner loop](../embedded/packages.cpp) services pending releases between ordinary jobs, at least once per eight turns of a continuously busy ordinary queue. Shutdown still drains pending storage.

## Verification and reproduction

CTest passed 33/33. Plugins move a proxy during marking, raise an exception and check that a hidden JS closure still reaches both graphs. They drop the last root, verify cleanup, reject a broken update, use the old service and load a valid update. Native tests cover stale cursors after cancellation, additional roots, cycles across pages, holding and mutating a weak target during reclamation, conservative array marking and the exact retry. Other suites exercise three and four runtimes, concurrent writes, 10,000 cycles in each direction and 50 reloads per language. These tests cannot establish safe slicing for arbitrary extensions.

Four alternating launches per case produced 128,000 ordinary-call samples. Values are P50 and P95 in microseconds. Summed CPU in timed intervals was 4.89 and 4.50 seconds, with median peak working sets of 64.54 and 64.68 MiB. Dense reads of 1,024 elements initiated by JS showed the largest initial regression. Eight additional paired launches for that case produced 32,000 samples at 70.5 / 199.0 previously and 72.7 / 200.5 now. The median regressed in both measurements with variable magnitude.

| Caller | Object or length | Previous | Current |
|---|---|---:|---:|
| Python | Small | 36.2 / 107.2 | 37.0 / 111.1 |
| Python | 256 | 66.2 / 187.6 | 68.3 / 175.6 |
| Python | 1,024 | 151.7 / 344.7 | 155.0 / 346.1 |
| JS | Small | 51.3 / 159.2 | 51.7 / 163.2 |
| JS | 256 | 51.3 / 166.4 | 49.8 / 164.1 |
| JS | 1,024 | 60.6 / 180.0 | 72.9 / 226.7 |

Follow the [build instructions](../embedded.en.md) and run these commands from the repository root. Rebuild any existing patched engines with the new hooks. The benchmark switch also runs the earlier comparison workloads.

```powershell
./cpp/embedded/verify.ps1 -Benchmark
$d = Resolve-Path target/embedded-runtime
$hostExe = "$d/build/cpp/embedded/rutis-embedded-host.exe"
$env:RUTIS_PYTHON_HOME = python -c "import sys; print(sys.base_prefix)"
$env:Path = "$env:RUTIS_PYTHON_HOME;C:/msys64/ucrt64/bin;$env:Path"
python -B cpp/tests/embedded_drain.py $hostExe "$d/packages" "$d/millionWeak.json" --count 1000000 --weak 1000000
$env:PYTHONHOME = $env:RUTIS_PYTHON_HOME
& "$d/build/cpp/embedded/rutis-python-gc.exe" 1000000
& "$d/build/cpp/embedded/rutis-python-gc.exe" 10000000
```
