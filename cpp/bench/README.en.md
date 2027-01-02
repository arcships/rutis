# C++ host lifecycle measurements (historical baseline)

These results precede removal of nlohmann/json. See [FTLC builds, hot reload and runtime measurements](framework.en.md) for current results.

[中文](README.md) · [Usage](../README.en.md)

Both versions ran on the same Windows x64 machine with an Intel Core Ultra X7 358H. The baseline is a copy of the C++ tree taken before the refactor. The new build isolates checks and source refreshes in separate processes and retains active instances on rejection. Both used GCC 16.2, Ninja, Release, `-O3 -DNDEBUG`, static linking, nlohmann/json 3.12.0 and Python 3.14.10. Rust tools were absent from the build PATH.

## Timing

Values are median / P95 in milliseconds. One warm-up preceded 11 core samples per case and nine host rounds in alternating order. Nearest-rank P95 is the maximum in these small samples.

| Operation | Before | After |
| --- | ---: | ---: |
| 800 rows, forward | 1.30 / 1.95 | 1.82 / 2.27 |
| 100 rows, reverse | 0.63 / 0.94 | 0.19 / 0.28 |
| 200 rows, reverse | 2.54 / 3.17 | 0.45 / 0.48 |
| 400 rows, reverse | 11.38 / 12.57 | 1.04 / 1.33 |
| 800 rows, reverse | 49.41 / 56.98 | 1.79 / 1.90 |
| 800 rows, leaf edit | 0.84 / 1.25 | 0.39 / 0.43 |
| Python cold load | 208.50 / 214.46 | 209.62 / 226.14 |
| Nested Python call | 0.679 / 0.789 | 0.765 / 0.818 |
| Config update | 11.97 / 12.60 | 6.65 / 7.06 |
| Check while running | 7.96 / 9.22 | 206.01 / 227.49 |
| Targeted source refresh | 13.48 / 14.02 | 197.14 / 222.24 |
| Reject candidate | 15.99 / 18.99 | 202.01 / 214.33 |

Reverse startup improved by about 27.6×. The reverse index and work queue add about 0.52 ms in forward order. Leaf edits include copying and comparing the full input through the common `Core::reconcile` API. The architecture regression test bounds reverse startup at 8192 queue visits for 4096 rows. Idle settlement adds zero visits and a transactional leaf replacement adds one.

The driver times C++ API calls with three Python rows, a provider, a consumer and an independent row. Call timing averages batches of 100. Each round changes config, edits source and checks it, refreshes another source edit, then attempts an update that throws after publishing. The baseline kept the original value after check in 0/9 rounds and retained the previous status and callable service after rejection in 0/9. Both counts reached 9/9 after the change. The baseline rejection time measures how quickly it returned an error with the service already out of action.

## Memory and CPU

Values are median / P95 in MiB. The tree sums working sets of the C++ driver and local runtimes. A psutil sampler sleeps 10 ms between observations. Each stage also ends with a working set reading. The sum can count shared pages repeatedly and miss short peaks. CPU time sums the last observed user and kernel times per process and is approximate.

| Working set | Before | After |
| --- | ---: | ---: |
| Host after cold load | 6.56 / 6.57 | 6.68 / 6.69 |
| Tree after cold load | 34.09 / 34.59 | 34.37 / 34.62 |
| Peak during check | 34.17 / 34.37 | 62.25 / 63.77 |
| Tree after refresh | 34.26 / 34.42 | 62.16 / 62.55 |
| Peak during rejection | 34.51 / 34.90 | 90.59 / 92.58 |
| Tree after rejection | 34.51 / 34.90 | 62.31 / 62.71 |
| Host after rejection | 6.76 / 6.78 | 6.94 / 7.00 |

Median CPU per host round rose from 0.33 to 0.73 seconds. The check process exits after inspection. A targeted refresh leaves two live versions because other rows still run in the original process. A subsequent candidate can briefly add a third Python process. A separate run verified every result through another 20 source refreshes of one row and 100 config updates. Two children remained at the end of every iteration, with 62.17 MiB on the first and 62.63 MiB on the last. The baseline kept one child at 34.26 and 34.61 MiB. Refreshing different rows can retain more processes. This experiment establishes no fixed memory cap.

## Build

Each version had one clean three-job library and CLI build. Timings exclude configuration, downloads, installation and tests. The single-file run invalidates the newly created `core.cpp` object, recompiles it, then archives and links.

| Metric | Before | After |
| --- | ---: | ---: |
| Clean wall / CPU seconds | 18.43 / 35.11 | 20.03 / 52.08 |
| Clean peak MiB | 1395.33 | 1326.03 |
| Single-file wall / CPU seconds | 2.72 / 2.55 | 2.97 / 2.80 |
| Single-file peak MiB | 319.75 | 341.39 |
| Stripped host bytes | 2,369,536 | 2,587,648 |

## Reproduction

From the repository root, place a copy of the old C++ tree in `before` and use a fresh output directory. Install CMake, Ninja, GCC, Python and psutil. The measured build preloaded the pinned JSON header, available as `--header path/to/json.hpp`. Keep Python assertions enabled.

```sh
python -m pip install psutil
python cpp/bench/measure.py before cpp target/measurement
python cpp/bench/measure.py before cpp target/measurement --step soak
```

Read `samples.json`, `summary.json` and `soak.json` under `target/measurement`. The baseline reproduces `marker: rollback failed: RuntimeError: candidate failed`. See [architecture.cpp](../tests/architecture.cpp), [versions.cpp](../tests/versions.cpp) and [host.py](../tests/host.py) for regression coverage.
