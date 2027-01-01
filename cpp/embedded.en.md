# Using PyPI and npm packages in one Rutis C++ host

[中文](embedded.md) · [Maintained profiles](README.en.md) · [Example](embedded/example/rutis.json) · [Historical engine experiments](archive/README.en.md)

Use stock CPython 3.14 and libnode on Windows x64. This optional executable runs trusted packages only. The regular C++ host and its process plugins use no embedded language engines.

- Each generation gets its own interpreter or Node environment by default. A nonempty `share` groups services by language, root and group within a prepare pass. Shared services run serially and cannot call other services.
- `rutis.call` uses the automatic transfer policy. Mutable records and arrays can travel as live views. Set `"views": false` for ordinary value calls. A service with `"batch": true` also accepts `__rutis_many(method, rows)` with up to 1,024 argument lists. The batch path uses value semantics.
- Compatible byte buffers carry their owner. Unsupported layouts need a copy. Holding a view can keep the previous generation alive after replacement. Drop unneeded views before expecting memory to return.
- The host tracks live dependencies between engines. It conservatively refuses any edge that would close a cycle across heaps, even between unrelated objects in the same heaps. The error is `cross-heap cycle rejected. Pass a value or release the previous view`. Acyclic sharing and cycles inside a single heap remain possible. See [lifetime tests](tests/embedded_values.cpp).
- The [collector measurements](bench/embedded-closure.en.md) cover a retired build. There is no cross-runtime collector or fixed pause guarantee in this package.

## Reproduction

Use PowerShell 7 at the repository root with tar, VS 2022 Build Tools (MSVC x64 and Windows SDK for the V8 adapter), Windows CPython 3.14 x64 including headers, import library and standard library, CMake, Ninja, MSYS2 UCRT64 GCC and OpenSSL, Node.js and npm. The script defaults to C:/msys64/ucrt64. Use -Toolchain, -PythonExe and -Work to override paths. Choose an empty work directory for a fresh build. Only the process benchmark needs the original Node runner's npm dependencies.

```powershell
./cpp/embedded/verify.ps1
./cpp/embedded/verify.ps1 -Backing  # Optional V8 backing store adapter
# After installing dependencies in node/rutis-runtime, optionally run with -Benchmark.
```

The script verifies the NuGet archive `Microsoft.JavaScript.LibNode.win-x64` 26.3.28, which carries libnode 26.15.0. `-Backing` also verifies the matching headers and builds the [MSVC adapter](embedded/CMakeLists.txt). The two builds are in `target/embedded-stock/stock` and `target/embedded-stock/store`. Deploy the matching Python standard library and python314.dll, libnode.dll, host dependencies and, for the second profile, rutis-backing.dll. The script installs fixtures under its work directory.

For a custom build set `RUTIS_EMBEDDED_PACKAGES=ON` and `RUTIS_LIBNODE_ROOT` to the extracted NuGet directory. Only set `RUTIS_NODE_HEADERS` for the matching adapter. An old `RUTIS_NATIVE_GC_ROOT` cache entry stops configuration. Start with a fresh build directory. Use `rutis::embedded` and `rutis::add_embedded_packages(registry)` before constructing Host. Windows applications with native addons need the [forwarded Node exports](embedded/CMakeLists.txt). This executable owns CPython initialization.

## What developers see

### Assembler

The first run copies an example into the work directory. In a fresh shell put the matching CPython directory on PATH and set RUTIS_PYTHON_HOME to that directory if needed. With default paths run

```powershell
$w = "target/embedded-stock"
$hostExe = "$w/stock/cpp/embedded/rutis-embedded-host.exe"
& $hostExe invoke display.show '[2500]' "$w/example/rutis.json"
```

```json
{
  "formatted": "7,500",
  "node_pid": 35692,
  "python_pid": 35692
}
```

The two PIDs change between runs but match within each call. [display.cjs](embedded/example/display.cjs) calls [quote.py](embedded/example/quote.py), which calls semver.major directly. Then display calls humanize.intcomma. Both published packages run without custom bindings. Python imports an injected rutis module and JS uses the global rutis.call. Declare the required services using inject.

### Plugin author

pypkg:words reads runtimes.pypkg.modules.words. jspkg:versions works the same way. The root is relative to the project. The module is a Python import name or a package or relative path resolved by Node createRequire. The alias is the default service name. Set service to override it and list development files relative to root in watch. Missing settings produce `missing package settings: words`. Empty exports produce `no public functions: words`.

The adapter exposes public Python routines and enumerable public JS functions, with default for a callable JS module. Use positional arguments with typed values, records with string keys and byte views. General object handles, callbacks, Map/Set, keyword arguments and async-only ESM entry points are out of scope. Only require-compatible modules have been exercised. The external contract is synchronous. The generation's thread waits for Python awaitables and JS promises. Background asyncio and libuv daemons, forced preemption and arbitrary heap migration are out of scope.

### Operator

`& $hostExe dev "$w/example"` watches configured files. A run --stdio client can explicitly request reload. Candidate generations import into fresh subinterpreters or Node environments. The test errors include `invalid syntax (pyflow.py, line 1)` and `SyntaxError: Unexpected identifier 'valid'`. Old services remain callable. Invalid files must be repaired on disk. Import side effects cannot be rolled back.

For a dependency change install a separate version root and predeclare both modules under different aliases with the same service name. Switch the row name to the other alias and reload the project. Changing runtimes settings directly still requires a restart. Separate module caches and dependency roots do not contain a process crash, malicious code or all native static state. Explicitly select a process for incompatible packages. There is no silent fallback.

## Compatibility and performance

[Regression tests](tests/embedded_packages.py) run humanize 4.12.1 / 4.13.0 and semver 7.7.2 / 7.7.3 concurrently in one PID. Switching roots preserves unaffected generations and survives restart. The tests also cover Promises, Python coroutines, missing injection, unsupported result types, calls after exceptions and rejection of Node dependencies accidentally resolved from a parent. Synchronous Node resolution hooks check both the entry and transitive file imports against root. CPython runs isolated without site, retaining the standard library.

| Case | In process | Existing process adapters |
|---|---|---|
| humanize.intcomma, semver.major and satisfies | Direct export discovery | Generic SDK entries generated by benchmark |
| Two versions of one Python package | Independent versions | Shared runner imports 4.12.1 first and retains it after changing search path |
| Two versions of one npm package | Independent environments work | Both require roots work |
| ws 8.23.4 server in noServer mode | Pass | Pass |
| @node-rs/crc32 1.10.6 native addon | Correct checksum in two environments and after refresh | Pass |
| Pillow 12.1.1 image creation | `module PIL._imaging does not support loading in subinterpreters` | Pass |

### Baseline before optimization

[Comparison](bench/embedded.py) on Windows x64 with GCC 16.2 Release, CPython 3.14.10 and Node 26.15.0. Five launches per configuration in alternating order with four services. Each launch runs five batches per direction. One outer request runs 500 sequential cross-language calls inside the plugin, including conversions, real package computation and one stdio round trip. Five edits per language per launch include the file write, explicit reload and first verified cross-call. Medians below, P95 in parentheses for the 25-sample rows. Automatic dev watching adds a 500 ms stability window. A separate check including polling took 628 ms for Python and 659 ms for JS.

| Four-service workload | In process | Existing process adapters |
|---|---:|---:|
| Startup to ready, ms | 298.56 | 460.12 |
| Python → Node, 500 calls, ms | 47.89 (58.70) | 145.01 (174.80) |
| Node → Python, 500 calls, ms | 49.94 (62.22) | 181.80 (202.44) |
| Python edit to verification, ms | 62.46 (78.21) | 169.87 (171.80) |
| JS edit to verification, ms | 78.68 (94.16) | 248.08 (263.33) |
| Process tree CPU time for 5,000 cross-calls, ms | 328.12 | 1,671.87 |
| Warm processes / RSS / private bytes, MiB | 1 / 83.92 / 63.09 | 3 / 141.80 / 149.85 |
| 250 ms after last reload, processes / RSS / private bytes, MiB | 1 / 97.46 / 76.12 | 5 / 286.42 / 309.64 |

The snapshots include the host and all its children at sampling time. Summed RSS can count shared pages repeatedly. Unchanged rows retain their original runtimes after partial refresh in the process baseline. Snapshots do not measure peaks or long-term leaks. Native addon compatibility runs separately.

[Scaling](bench/embedded_scale.py) uses equal numbers of humanize and semver services on matching versions. Three launches per size with every row called, medians shown. In process each live instance generation gets a dedicated interpreter and thread. The existing adapters share one process per language.

| Service count | Embedded startup ms / RSS MiB | Process startup ms / RSS MiB |
|---:|---:|---:|
| 2 | 197.15 / 63.02 | 413.44 / 141.33 |
| 8 | 449.40 / 124.66 | 470.22 / 142.80 |
| 16 | 747.64 / 204.98 | 518.35 / 146.87 |
| 24 | 1069.52 / 285.00 | 515.65 / 146.83 |

Small groups of frequently communicating trusted services and version conflicts suit this implementation. Many rows sharing dependencies can use the existing process adapters. These results apply to this machine and workload. There is no automatic interpreter pooling by dependency set. Raw output is in results.json and scale.json in the work directory.
