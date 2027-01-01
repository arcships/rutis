# In-process object views in Rutis

[中文](embedded-graphs.md) · [Build](../embedded.en.md) · [Native bytes](embedded-native.en.md) · [Lifecycle test](../archive/original/tests/embedded_graphs.py)

> Historical experiment. To replay these steps, [restore the snapshot](../archive/README.en.md). See the [current scope](../../docs/design-cpp-transition-2026-12-31.en.md) for the maintained features.

This is the historical forced-view experiment. For current routing, two-heap cycles and new tests see [Live writes and multi-heap GC](embedded-stable.en.md).

## What developers see

**Integrator**　Set `"views": true` in the caller's module entry, for example `"source": {"root":"a","module":"source","views":true}`. It affects regular positional arguments sent through this caller's `rutis.call`. The default is by value. Batches retain their existing validation and conversion. For one call use Python `rutis.call_view` or Node `rutis.callView`. Only expose mutable aliases to trusted components.

**Plugin author**　Inject sink into source. The tested `source.check` returns `[True, 8, True]`. There is no manual shared allocation, registration or release.

~~~python
import rutis
def check():
    leaf = {"n": 7}
    root = {"left": leaf, "right": leaf, "items": [leaf]}
    root["self"] = root
    result = rutis.call("sink", "edit", root)
    return [result is root, leaf["n"], root["items"][1] is root]
~~~

~~~js
exports.edit = x => {
    if (x.self !== x || x.left !== x.right) throw Error("alias lost")
    x.left.n++
    x.items.push(x)
    return x
}
~~~

Returning a proxy to the origin restores the same object. New return values are copied by default. Use `return rutis.view(obj)` to export a new graph with identity and cycles. Sending a view over JSON or a process protocol fails with `live view requires an in-process call`.

**C++ embedder**　Use `rutis::view(std::move(tree))` to publish a read-only C++ Value tree. Moving preserves storage. The host validates the tree before publication. Passing an lvalue copies it first. Use `view_get`, `view_set`, `view_size` and `view_text` for handles exported from plugins. Writing a read-only C++ view raises `read-only C++ view`. The test prints `PASS native graph cycles, read-only C++ tree, text and teardown`.

**Operator**　After replacement, new service requests go to the next generation. Old views access old data until the last reference disappears. Holding a view keeps its interpreter and thread alive. This does not migrate old objects into new code or forcibly stop a stuck native extension.

## What is shared

| Source | Behavior |
|---|---|
| Exact Python dict and list, plain JS objects and dense arrays | Containers stay on the original heap. Pass the root handle and access children on demand. Writes, repeated references and cycles retain identity. Consumers use JS Proxy or Python MutableMapping and MutableSequence |
| Long Python strings with one- or two-byte representation | Borrow immutable storage through [Node-API external strings](https://nodejs.org/api/n-api.html#node_api_create_external_string_latin1). V8 can copy. `rutis.viewStats()` reports cumulative external and copied counts in this environment. ASCII, Latin-1 and Chinese returned `[3, 0]` |
| Long JS text without surrogate code units | Pin the string in V8. Python gets a lazy text view with local length. Indexing and contiguous slices convert just that part. Calling `str(x)`, comparing, encoding or delegating string methods materializes Python text |
| Strings shorter than 256 code units, four-byte Python storage, JS text containing surrogates | Convert by value to avoid splitting characters. See [CPython Unicode storage](https://docs.python.org/3/c-api/unicode.html#c.PyUnicode_KIND) |
| Locally constructed records and lists written through a view | Import new data by value. A nested reference back to a node from the same owner restores the original link. Numbers, booleans, keys and enumerated key lists pass by value |

Use default calls with packages requiring exact dict, list or str types or their native layouts. Views target string keys, ordinary enumerable data properties and selected array operations. Class instances, arbitrary getters, functions, sparse arrays, native pointers and full JS array semantics are out of scope. JS arrays support reads, writes, push, pop, shift and unshift. Direct length changes, holes and splice are rejected. Individual field operations run serially on their owner thread. Compound updates are not atomic.

## Lifetime and safety boundaries

- Each proxy keeps a strong Python or Node-API reference through C++. Weak caches preserve proxy identity. During synchronous waits the owner can service data operations on published objects. Service admission and call-cycle checks remain in Core. Operations waiting longer than two seconds to start fail with `live view owner busy`. An operation already running may finish.
- A graph's cycles stay in one native GC heap. Consumers can create back edges such as `x.new = {link:x}`. Reciprocal strong roots between heaps fail with `reciprocal VM ownership would leak a graph`. This conservative check is per interpreter and may reject independent objects. Grafting a handle from another owner raises `foreign graph edge`. There is no general cross-heap tracing collector.
- When GC drops the final proxy, cleanup is queued on the original thread. Node drains pending finalizers. Retirement notifies consumers to collect unreachable views. Tests explicitly trigger GC to check reachability. Application code does not have to do so.

## Measurements

Windows x64, GCC 16.2 Release, MSVC 14.44 V8 helper, CPython 3.14.10 and Node 26.15.0. The control was the previous host with automatic native byte borrowing. Three independent launches per mode, direction and workload with alternating order. Per-call median / P95 in ms, measured in the caller. Peak working set is the median process peak in MiB. Samples include routing, conversion and real package work, excluding input construction and external stdio. Every result was checked.

| Direction | Workload | Previous by value | Live views | Peak working set |
|---|---|---:|---:|---:|
| Python → Node | Small record | 0.0440 / 0.0928 | 0.0657 / 0.1554 | 63.65 → 64.98 |
| Node → Python | Small record | 0.0420 / 0.0933 | 0.0749 / 0.1457 | 65.69 → 64.93 |
| Python → Node | One row of 4096 | 5.9972 / 6.9830 | 0.2031 / 0.4639 | 73.36 → 64.52 |
| Node → Python | One row of 4096 | 7.1396 / 8.3263 | 0.1769 / 0.4111 | 79.56 → 65.27 |
| Python → Node | Scan 256 integers | 0.0982 / 0.2004 | 5.3895 / 6.9464 | 62.96 → 63.84 |
| Node → Python | Scan 256 integers | 0.1035 / 0.2321 | 5.3909 / 7.1005 | 64.52 → 65.92 |
| Python → Node | Prefix and length | 1.1328 / 1.5461 | 0.0498 / 0.1724 | 67.90 → 65.44 |
| Node → Python | Prefix and length | 1.5201 / 1.9354 | 0.0806 / 0.2113 | 64.07 → 61.30 |
| Python → Node | String directly to CRC | 1.2876 / 1.7389 | 0.1789 / 0.4211 | 69.15 → 65.64 |
| Python → Node | Buffer.from + CRC | 1.4072 / 1.8278 | 0.3947 / 0.6670 | 69.11 → 131.25 |
| Node → Python | encode + CRC | 1.6924 / 2.1217 | 1.1050 / 1.3849 | 65.29 → 63.35 |

Per mode and direction there were 3,000 small records, 60 sparse reads, 75 dense scans, 300 partial string reads and 225 samples per CRC path. npm semver 7.7.2 parsed versions and PyPI humanize 4.12.1 formatted numbers. Text was 1 MiB of ASCII. Full reads used npm @node-rs/crc32 1.10.6 and PyPI crc32c 2.9.post0. Compare within a direction because the algorithms differ. All 795 long string imports into V8 reported external storage including warm-ups. Packages may still allocate internally.

Prefer passing text directly to packages that accept it. Explicit Buffer.from allocates byte storage and the measured peak rose to 131.25 MiB. Every container access runs on the owner thread. Repeated element round trips are expensive. Keep the default value path for small records and dense scans. Use native byte borrowing for data already held in contiguous byte storage.

## Cycles, GC and hot reload

A separate process per direction created 10,000 distinct graphs with self-links and shared children plus five warm-ups. Python tracked a weak marker inside each graph and Node tracked each root with WeakRef. Each call verified cycles and identity and ran a real package. After dropping the final root, both VMs collected garbage. The first probe found zero surviving markers or roots in both directions. Process CPU includes construction, weak tracking, other threads, GC and command handling. Working sets were sampled after warm-up, after the loop and after GC.

| Direction | Median / P95, ms | CPU seconds | Working set MiB |
|---|---:|---:|---:|
| Python → Node | 0.190 / 0.439 | 2.141 | 63.32 → 76.89 → 73.19 |
| Node → Python | 0.224 / 0.500 | 2.828 | 64.20 → 77.68 → 77.16 |

Working sets remained above their starting points. These probes establish that the tracked objects became unreachable. Allocator retention and the weak observers themselves can consume memory. This finite test cannot establish a permanent bound.

Each direction replaced the source plugin 50 times. The recipient kept reading and writing the old cycle and verified aliasing, long text, arrays and package output. Additional tests covered rollback on syntax errors and five replacements of both endpoints. From reload request through verification, including stdio, median / P95 was 62.88 / 79.20 ms for Python sources and 79.95 / 96.36 ms for Node. Threads went from 15 to at most 16 and back to 15. After all reloads the working sets went from 64.03 to 77.75 MiB and from 63.95 to 66.23 MiB. The C++ regression also read and wrote retained graphs after host shutdown and dropped the last handle.

## Reproduction

Save the previous executable and matching DLLs in `target/embedded-graph/before` first. The evidence archive includes the baseline source patch. Omit `--before` to compare default and view modes on the same executable.

~~~powershell
$w = "target/embedded-repro"
./cpp/embedded/verify.ps1 -Work $w
$env:PATH = "$(python -c 'import sys;print(sys.base_prefix)');C:/msys64/ucrt64/bin;$env:PATH"
$bin = "$w/build/cpp/embedded/rutis-embedded-host.exe"
$p = "$w/packages"
$out = "target/embedded-graph"
$old = "$out/before/rutis-embedded-host.exe"
python -B cpp/bench/embedded_graphs_bench.py $bin $p "$out/compare.json" --launches 3 --before $old
python -B cpp/bench/embedded_graphs_bench.py $bin $p "$out/direct.json" --direct --launches 3 --before $old
python -B cpp/bench/embedded_graphs_bench.py $bin $p "$out/stress.json" --stress 100 --launches 1
python -B cpp/tests/embedded_graphs.py $bin $p --rounds 50 --output "$out/reload.json"
~~~
