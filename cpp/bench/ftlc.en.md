# FTLC build measurements for Rutis

[中文](ftlc.md) · [Build guide](../README.en.md)

> Historical baseline. See the [current scope and acceptance tests](../../docs/design-cpp-transition-2026-12-31.en.md) before using these results.

Windows 11 x64, Intel Core Ultra X7 358H, FTLC 0.4.27 experimental Windows build. Every job starts a new compiler process with `-std=c++23 -j4 --cache=off` and produces a complete executable from all host sources. One warm-up pair precedes 21 measured pairs, full build followed by an edit. Times show median / P95, CPU is the median, and memory is the maximum across all 42 timed builds.

| Build | Full ms | One edit ms | Edit CPU ms | Max working set MiB | Max commit MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| Previous value type `-O0` | 314.75 / 322.03 | 313.24 / 326.18 | 406.25 | 234.12 | 414.73 |
| Value `-O0` | 143.94 / 147.71 | 143.88 / 149.02 | 187.50 | 132.66 | 303.29 |
| Value `-O3` | 323.16 / 334.18 | 324.53 / 332.54 | 812.50 | 202.72 | 367.70 |

All 21 development builds finished within two seconds. All 21 edits finished within 200 ms. Both memory metrics stayed below 500 MiB. First warm-up times were 144.15 ms and 143.92 ms respectively. No release edit reached 200 ms. The comparison uses the same Windows process and path adaptations with nlohmann/json 3.12.0. The original tree compiled with FTLC reported `rutis-host: fork failed` when starting a Python plugin.

## Timing boundaries

- The [driver](ftlc_build.py) copies the source into a scratch directory and removes its previous output before each full build. It then changes one error message in `Core::Impl::call` with a unique number per edit. Both jobs compile and link the whole program. No function-level cache or running process patch is involved.
- Build timing starts before launching FTLC and ends at process exit, including PE output. Source staging, writing edits, testing and launching the host are separate. Windows process counters provide peak working set, peak commit and CPU time. A preliminary 16-thread run used about 689 MiB of commit. Four threads reduced this to about 303 MiB and became the script default.
- Every resulting host runs `invoke absent.get []` with an empty configuration. The driver checks both the exit status and message. Combined compilation and verification after a development edit took 987.81 ms median, 1981.12 ms P95. [Subsequent tracing](resident.en.md) located most of this variable delay before main on the first launch of a newly changed executable. This probe loads no Python plugins.
- A separate run from an existing PowerShell session timed the entire [quick build command](../build_ftlc.ps1) after each source edit and checked for distinct output hashes. The first invocation took 247.34 ms, followed by 21 samples at 138.84 ms median, 146.41 ms P95 and 167.80 ms maximum. Seven subsequent standalone Python driver invocations in a separate run took about 216 ms median including interpreter startup.

## Reproduction

From the repository root, run the following commands. Tests cover values, 105 configuration cases, native instances, rollback, Python, Node and Go. See the build guide for SDK prerequisites. The benchmark uses only the Python standard library and Windows counters.

```powershell
.\cpp\build_ftlc.ps1
python -B cpp/build_ftlc.py --test
python -B cpp/build_ftlc.py --test --release --out-dir target/ftlc/release
python -B cpp/bench/ftlc_build.py --out target/ftlc/measurements/dev.json
python -B cpp/bench/ftlc_build.py --release --out target/ftlc/measurements/release.json
```

For the comparison, extract the measurements archive's `comparison` directory into the same root.

```powershell
python -B cpp/bench/ftlc_build.py --source comparison/before --extra-include comparison/include --out target/ftlc/measurements/previous-ftlc.json
```

The results include source digests, compiler version and digest, first runs, individual samples and summaries. A separate GCC/Ninja dependency check showed that 9 of 17 host translation units now depend on `core.hpp`, down from 15 of 15.
