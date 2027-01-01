# Local C++ framework regressions and FTLC measurements

[中文](framework.md) · [Regression index](guarantees.en.md) · [Usage](../README.en.md)

> Historical baseline. See the [current scope and acceptance tests](../../docs/design-cpp-transition-2026-12-31.en.md) before using these results.

Windows 11 x64, FTLC 0.4.27 and Python 3.14.10. The baseline is a snapshot of the uncommitted C++ working tree at the start of this change, with repository HEAD at `24855b06`. The Rust 0.25.2 guarantee register provides the behavioral reference. No Rust suite or business application was run for this comparison.

## Build

Both snapshots used `-std=c++23 -O0 -j4 --cache=off`. The table reports medians of nine runs after a warm-up, including the median per-run peak memory. A single edit changes a diagnostic in `Core::Impl::call` in a temporary copy, rebuilds the full host and runs it to check the new result.

| Metric | Before | After |
| --- | ---: | ---: |
| Full compile and link | 135.08 ms | 171.97 ms |
| Compile and link after one edit | 136.08 ms | 176.61 ms |
| Full build CPU time | 203.13 ms | 250.00 ms |
| Full build peak working set | 131.72 MiB | 158.37 MiB |
| Full build peak commit | 303.27 MiB | 336.78 MiB |
| Host executable | 908,288 B | 1,182,720 B |
| Single edit rebuild and launch verification | 630.02 ms | 727.00 ms |

Full and single-edit build p95s were 194.67 and 182.61 ms. All nine single-edit builds were below 200 ms and 500 MiB. Launch latency varied considerably. The rebuild and verification p95 was 2034.68 ms. With nine samples p95 is the maximum.

## Editing a real host function

A separate test changed `Host::status` nine times and checked the returned value each time. The resident host generated and switched one function per edit. This measurement predates the [incremental front end](project.en.md) and used a full front-end pass on each edit. Of 477 functions, 463 had bound native entries. Initial startup took 2182.17 ms. An additional test changed two functions in one save, retaining the Python plugin PID, generation and counter. A batch containing an unbound function was rejected in full.

| Metric | Fresh build and launch | Resident |
| --- | ---: | ---: |
| Save through verification, median | 839.49 ms | 385.06 ms |
| Save through verification, p95 | 1398.54 ms | 604.03 ms |
| Median compilation | 187.08 ms | 350.09 ms |
| Median verification, including any launch | 604.07 ms | 12.39 ms |
| Median CPU time | 265.63 ms | 359.38 ms |
| Median peak working set | 158.99 MiB | 235.09 MiB |
| Median peak commit | 336.78 MiB | 305.61 MiB |

The final resident working set was 110.59 MiB with 177.48 MiB of private memory. Fresh peaks are the larger of compiler and host peaks. Resident peaks are cumulative since startup. Independently calculated stage medians need not sum to the median of totals.

## Runtime

Five paired runs alternated snapshot order with a common driver. Native figures use the median of 11 warm measurements per run. Calls use amortized batch times. Python tests use the repository SDK to check configuration updates, isolated validation, module refresh, rollback and unaffected generations. psutil samples about every 10 ms. Brief peaks can be missed, and summed working sets can double-count shared pages.

| Median metric | Before | After |
| --- | ---: | ---: |
| 800 rows in reverse dependency order | 2.546 ms | 2.611 ms |
| Replace the leaf among 800 rows | 0.508 ms | 0.528 ms |
| Native service call | 135 ns | 138 ns |
| Python scenario cold start | 220.94 ms | 239.49 ms |
| Cross-process call | 0.872 ms | 0.948 ms |
| Configuration only | 8.94 ms | 7.00 ms |
| Python source refresh | 212.94 ms | 217.48 ms |
| Candidate failure and rollback | 236.02 ms | 222.44 ms |
| Peak host driver working set | 6.38 MiB | 6.55 MiB |
| Peak process tree working set including candidate and SDK | 88.91 MiB | 91.71 MiB |
| Process tree CPU for the whole runtime scenario | 0.797 s | 0.875 s |

A separate run verified 20 refreshes and 100 configuration updates. Every round ended with two Python children. Host working set went from 6.54 to 6.55 MiB. Tree working set went from 61.92 to 62.15 MiB with a sampled peak of 92.66 MiB including checks and temporary candidates. This short test cannot exclude longer-term leaks.

## Reproduction

Prepare the resident compiler sources and tools as described in the [project guide](project.en.md). The last command needs psutil and the preserved baseline snapshot. On another checkout point it at an equivalent older C++ tree. Run from the repository root.

```powershell
python -B cpp/build_ftlc.py --test
python -B cpp/build_ftlc.py --release --out-dir target/ftlc/release --test
python -B cpp/project/build.py --host-only
python -B cpp/tests/project.py --python
python -B cpp/bench/ftlc_build.py --runs 9 --out target/ftlc/measurements/build.json
python -B cpp/bench/ftlc_project.py --runs 9 --out target/ftlc/measurements/iterations.json
python -B cpp/bench/framework.py --before target/ftlc/framework-p01-b220fd5/before --runs 5 --soak --out target/ftlc/measurements/framework.json
```
