# Measuring hot reload from C++ file saves

[中文](resident.md) · [Usage and diagnostics](../../docs/design-cpp-resident-2026-12-28.en.md) · [Original build measurements](ftlc.md)

> Historical experiment. To replay these steps, [restore the snapshot](../archive/README.en.md). See the [current scope](../../docs/design-cpp-transition-2026-12-31.en.md) for the maintained features.

Start from the extracted bundle root. Change `2 * x` to `3 * x` in [transform.cpp](../archive/original/resident/example/transform.cpp) and save. The host prints `reloaded transform.cpp #3 eval(3)=9 eval(-2)=-6`. The example only needs local files and a trusted development host.

```powershell
.\target\ftlc\resident\rutis-host-ftlc.exe dev cpp/resident/example --resident
```

## File edits

Windows 11 x64, Intel Core Ultra X7 358H, FTLC 0.4.27. One separately recorded warm-up precedes 1,000 consecutive file writes per case. Times are in ms and memory in MiB. P95 uses nearest rank. CPU is the host mean per edit.

| File saved | Write median | End-to-end median | P95 | Under 10 ms | CPU | Peak working set | Peak commit |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| transform.cpp | 0.235 | 8.662 | 13.639 | 649 / 1000 | 4.08 | 17.56 | 49.21 |
| unavailable.cpp | 0.231 | 8.506 | 17.730 | 522 / 1000 | 4.03 | 17.42 | 49.21 |

The [driver](../archive/original/bench/ftlc_iteration.py) starts timing at edit generation. It includes writing and closing the file, directory notification, coalescing, source reads, in-memory compilation and linking, installation, dispatch checks, the final file comparison, retiring the previous version and reading the text result. Model inference, process startup and full regression runs are excluded. First iterations took 14.45 ms and 7.92 ms. System load and file access affect tail latency. Both medians fell below 10 ms and both P95s exceeded it.

- The service case changes N in `state + x*2 + N` with existing state 7. The test independently checks both real calls every iteration. The diagnostic case changes the suffix, checks `absent.get` and independently reads the last error. The existing management channel seeds state and checks the final status and results. Only file writes deliver code. The standalone test also runs with stdin disconnected.
- Each batch kept one host. A Windows Job Object counted zero new processes during editing. Row generations and plugin state stayed intact. The host probes check dispatch and diagnostics. Domain expectations belong in assertions or separate tests.
- Two registered files next to the configuration are supported. The host waits synchronously for the entire changed file to compile. Restart reads saved source and resets runtime state. Only use trusted code.
- A prior 21-run comparison on the same machine that rebuilt an EXE for the same service function took 789.64 ms median at -O0. The historical trace below explains the original launch time. Current raw measurements are `target/ftlc/measurements/files-resident.json` and `files-diagnostic.json`.

## What the 988 ms covered

Across the original 21 edits in dev.json, compilation and linking took 143.882 ms median. Starting another host to verify the edit took 848.298 ms median. The median of pairwise totals was 987.806 ms. Medians of individual stages need not add up to the median of the total.

The [startup trace](ftlc_startup.py) instruments main in a scratch copy. Python perf_counter and FTLC's Windows CLOCK_MONOTONIC share QueryPerformanceCounter. Each iteration edits a diagnostic number, runs `invoke absent.get []` with an empty configuration, checks status and text and immediately repeats the same executable. The two 21-run batches measured ordinary builds before and after wiring in the development entry point. First launches varied widely. The difference between batches cannot be attributed to the code change.

| Stage median in ms | Trace 1 | Trace 2 |
| --- | ---: | ---: |
| Compile and link | 140.252 | 137.848 |
| Launch request to main | 694.037 | 1445.003 |
| Time in Popen, overlaps the previous row | 689.179 | 1441.548 |
| Parse arguments | 0.008 | 0.009 |
| Construct Host | 0.042 | 0.038 |
| Read and load configuration | 0.175 | 0.168 |
| Call, unwind, report | 0.023 | 0.021 |
| Exit and collect | 0.861 | 0.864 |
| Complete first probe | 695.295 | 1446.038 |
| Complete repeat probe | 6.907 | 6.851 |

The median share of probe time before main was 99.83% and 99.89%. The trace locates the delay around process creation and startup. It cannot distinguish loading, trust checks or other system components. System security settings were left unchanged.

## Reproduce

The [clean build](../README.en.md#ftlc-development-build) provisions private inputs. The SDK ships the embedded host only. For a manual development build put [FTLC 0.4.27](https://github.com/rysana-os/ftlc/releases/tag/0.4.27) for Windows x64 at `target/ftlc/toolchain/ftlc.exe` and its LF source tree under `target/ftlc/toolchain/upstream`, or set FTLC and FTLC_SOURCE. The source commit is `7e7f8b3c66b0788b1460b643a3eeab1c93bbea28`. Use Git and Python 3.10+. Optional `--python` requires 3.12+ and the repository SDK. The builder patches a private copy and caches the library image by content. Use a new `--out-dir` to measure a cold build.
```powershell
python -B cpp/resident/build.py
python -B cpp/tests/resident.py --python
python -B cpp/bench/ftlc_iteration.py resident --runs 1000
python -B cpp/bench/ftlc_iteration.py diagnostic --runs 1000
python -B cpp/bench/ftlc_iteration.py fresh --runs 21
python -B cpp/bench/ftlc_startup.py --runs 21
```
