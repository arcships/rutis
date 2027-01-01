# Adaptive transfer and cross-runtime cycle collection in Rutis

[中文](embedded-adaptive.md) · [Build and package isolation](../embedded.en.md) · [Native bytes](embedded-native.en.md) · [Earlier view experiment](embedded-graphs.en.md)

> Historical experiment. To replay these steps, [restore the snapshot](../archive/README.en.md). See the [current scope](../../docs/design-cpp-transition-2026-12-31.en.md) for the maintained features.

Historical measurements. The default now follows [Live writes and multi-heap GC](embedded-stable.en.md).

## What developers see

**Integrator**　Inject sink into source. Omit the caller's `views` field. For fixed behavior, `"views": false` selects regular value calls. Use `"views": true` or a per-call `call_view` or `callView` to force borrowed inputs. Forced modes keep the existing return convention, with explicit exports through `rutis.view`. Only run trusted code in process.

**Plugin author**　The tested `source.check` returns `[True, True, 42]`. Object a stays in CPython and b stays in V8. Both heaps retain links to the original objects. Neither side needs registration, manual shared allocation, explicit release or a GC call.

~~~python
import rutis

def check():
    a = {"n": 7}
    a["self"] = a
    b = rutis.call("sink", "link", a)
    b["v"] = 42
    return [b is a["peer"], b["parent"] is a, a["peer"]["v"]]
~~~

~~~js
exports.link = a => {
    const b = {parent: a, v: 0}
    a.peer = b
    return b
}
~~~

**C++ embedder**　Use `rutis::view(std::move(tree))` for a read-only tree and `view_get` and `view_set` for published handles. C++ handles keep reachable objects alive. The regression reads back edges and updates the peer after both generations have changed and the host has shut down. It prints `PASS native graph cycles, read-only C++ tree, text and teardown`. Arbitrary C++ pointers and shared_ptr cycles are outside the collector.

**Operator**　Use the Windows x64 build with the V8 helper and GIL-enabled CPython 3.14. Old generations can still serve data operations. New service calls go to the replacement. Keeping old graphs extends the lifetime of their threads and does not migrate objects to new code. JSON and process export fail with `live view requires an in-process call`. An operation that cannot start within two seconds is cancelled with `live view owner busy`. Unsupported cycles raise `unsupported heap cycle` or `cycle spans more than two heaps`.

## Default selection and writes

Regular `rutis.call` checks the binding. Automatic transfer applies between embedded language executors. A weak cache does not keep service generations alive. Core still controls admission, call cycles and cancellation. Results of automatic calls are classified too. Batches retain whole-batch checks and value conversion. Existing native byte borrowing rules still apply.

| Input or access | Behavior |
|---|---|
| Flat primitive record up to 32 keys, flat array up to 512 elements | Default to a snapshot. The recipient gets a regular dict/object or list/Array. Changes to the copy do not write through |
| An array of 32 to 512 signed 32-bit integers | A contiguous integer block can reconstruct the ordinary target list or array. This is a bulk copy. Overflow, negative zero, floats and booleans fall back to general conversion |
| Nested objects, cycles, repeated container arguments, large containers | Use live native proxies. If any argument needs a graph, preserve identity across the other containers in the same call. Existing handles or more than 32 positional arguments can also trigger the conservative view path |
| Sparse reads of large arrays | Fetch the requested nodes on demand |
| Third consecutive array index in a call | Only while the source is waiting, prefetch up to 1024 consecutive ordinary numbers, booleans and nulls. Stop at objects, accessors or non-finite numbers. A proxy write, owner resumption or subsequent invocation invalidates the window |
| Ordinary text of at least 4096 code units | V8 may directly use compatible one- and two-byte Python strings. Python gets a lazy view of suitable JS text. Surrogates and four-byte storage retain conversion paths. Graph fields and forced views use the earlier 256-unit threshold |
| New local containers assigned through remote fields | Genuine bidirectional CPython ↔ V8 links. Returning a proxy to its owner restores native object identity |

Selection is heuristic. Use fixed modes for strict copy or alias contracts, especially when a package requires exact dict, list or str types or a function depends on argument mutation. Synchronize concurrent writes and compound updates. Windows only track mutations through the bridge.

## Two-heap collection

1. On the owner lane under the GIL, visit exact Python dicts, lists, tuples and bridge proxies reachable from exports. Compare known internal edges and pins with [CPython reference counts](https://docs.python.org/3.14/c-api/refcounting.html). Preserve unknown references, shared capsules and extra C++ handles conservatively.
2. Only enter an idle Node lane. Encode dependencies from JS tokens through Python back to JS targets in a temporary [WeakMap](https://developer.mozilla.org/en-US/docs/Web/JavaScript/Reference/Global_Objects/WeakMap). Temporarily weaken only eligible [Node-API references](https://nodejs.org/api/n-api.html#napi_reference_unref). V8 decides reachability. Restore surviving pins before the Python lane resumes.
3. Queue finalization on the owning thread. After the final JS token drops, collect any remaining Python self-cycle. Idle trials back off and busy peers defer collection. Timing varies.
4. Support covers CPython and V8 pairs. Each pass stops at 262144 container edges or 1048576 reverse traversal steps. A budget overrun aborts that trial without forcing release. Very large graphs, opaque extensions or custom objects can keep references alive. Arbitrary multi-heap tracing and resurrecting finalizers are outside the guarantee.

## Performance and resources

Windows x64, GCC 16.2 Release, MSVC 14.44 V8 helper, CPython 3.14.10 and Node 26.15.0. The preceding host ran in copy and forced-view modes. The new host omitted views entirely. Each combination ran in three independent launches with rotating order, for 108 host processes and 26,640 checked samples. Plugin timers include the round trip and third-party computation, excluding input construction and external stdio.

Each policy and direction measured 3,000 small records, 120 short dense scans, 75 sparse row lookups, 900 point queries on 1024 items, 45 scans of 1024 items and 300 partial text reads. npm semver 7.7.2 parsed versions and PyPI humanize 4.12.1 formatted numbers. Both packages also ran in the mixed-heap test. Separate regressions used @node-rs/crc32 and crc32c.

Each latency cell shows median / P95 in microseconds. The final column reports median peak working set across three processes in MiB for copy / forced view / automatic.

| Direction | Workload | Previous copy | Previous forced view | Automatic | Peak MiB |
|---|---|---:|---:|---:|---:|
| Python → Node | Small record | 34.60 / 81.10 | 61.00 / 134.70 | 36.75 / 85.00 | 64.12 / 65.43 / 63.56 |
| Node → Python | Small record | 41.60 / 79.80 | 68.80 / 133.30 | 40.30 / 81.10 | 65.55 / 64.88 / 65.87 |
| Python → Node | Scan 256 integers | 89.85 / 200.20 | 5195.20 / 6964.60 | 58.85 / 230.60 | 63.34 / 63.67 / 63.33 |
| Node → Python | Scan 256 integers | 83.85 / 203.50 | 4719.40 / 6054.30 | 67.35 / 173.10 | 65.02 / 65.96 / 64.59 |
| Python → Node | One row of 4096 | 6184.80 / 7372.80 | 166.70 / 431.70 | 172.50 / 396.70 | 73.59 / 64.60 / 64.18 |
| Node → Python | One row of 4096 | 7690.30 / 8600.00 | 176.10 / 396.50 | 178.30 / 385.20 | 88.70 / 64.99 / 65.08 |
| Python → Node | One integer of 1024 | 104.15 / 187.70 | 67.45 / 145.20 | 62.10 / 137.80 | 63.65 / 64.22 / 64.07 |
| Node → Python | One integer of 1024 | 115.65 / 197.90 | 77.30 / 166.50 | 74.85 / 146.30 | 64.93 / 64.67 / 64.77 |
| Python → Node | Scan 1024 integers | 200.00 / 310.40 | 20099.10 / 23795.60 | 513.00 / 766.90 | 63.32 / 63.49 / 64.55 |
| Node → Python | Scan 1024 integers | 202.20 / 315.30 | 24727.20 / 30164.20 | 594.40 / 1031.20 | 64.49 / 66.91 / 67.66 |
| Python → Node | 1 MiB text prefix and length | 1188.35 / 1575.90 | 45.40 / 158.30 | 49.80 / 162.30 | 68.43 / 65.29 / 65.06 |
| Node → Python | 1 MiB text prefix and length | 1400.35 / 1907.10 | 94.35 / 243.80 | 87.65 / 227.50 | 64.17 / 61.04 / 61.10 |

The point and scan workloads use the same 1024-integer shape. Prefetch saves most thread hand-offs but still has index, proxy and window costs. Copying up front can win for a full scan. Sparse access avoids converting the whole graph. Short CPU samples are coarse. The archive retains raw counters. The following table focuses on longer runs.

### Two-heap collection

The [cycle regression](../archive/original/tests/embedded_cycles.py) created 10,000 independent pairs of mutually referencing native objects per direction. Python tracked a marker with a weak set and Node tracked actual objects using WeakRef. Neither side invoked GC manually. Only the caller held one cycle and only the recipient held another. The other 9,998 had no external roots. In both directions the probes converged to 2 on both heaps, then 1 after clearing the first root, then 0 after clearing the second. Surviving objects remained readable and writable. Probes waited at least 150 ms and do not measure the exact pause.

| Direction | Creation and validation seconds | Process CPU seconds | Initial → highest batch sample → post-GC working set MiB | Highest sampled threads |
|---|---:|---:|---:|---:|
| Python → Node | 7.833 | 4.625 | 62.76 → 63.12 → 61.16 | 15 |
| Node → Python | 7.754 | 2.078 | 63.2 → 106.25 → 67.86 | 15 |

Creation includes calls in batches of 40, validation and external commands. CPU includes collection and probes. Discrete samples do not establish instantaneous peaks or a permanent bound. Cleared weak references do not require an allocator to return all memory immediately.

### Reload safety

The [reload regression](../archive/original/tests/embedded_graphs.py) replaced the source 50 times per direction. Receivers kept the old graph and verified self-links, cross-heap back edges, aliases, array writes, long text and package output. There was also one syntax failure rollback and five replacements of both sides. This test includes explicit GC pressure. Times include reload, external stdio and verification. Final working set includes replacing both sides. C++ roots remained usable after host shutdown.

| Source | Median ms | P95 ms | Initial → highest sample → final threads | Initial → final working set MiB |
|---|---:|---:|---:|---:|
| Python | 62.72 | 64.5 | 15 → 17 → 15 | 59.57 → 75.31 |
| Node.js | 77.42 | 79.73 | 15 → 17 → 15 | 60.87 → 68.63 |

## Reproduction

Build the control host in a separate clean checkout at the same revision using the baseline patch in the evidence archive. Save the previous EXE and matching DLLs under `target/embedded-smart/before`. Omit `--before` to compare fixed modes of the new binary instead.

~~~powershell
$w = "target/embedded-repro"
$t = "target/embedded-smart"
./cpp/embedded/verify.ps1 -Work $w
$env:PATH = "$(python -c 'import sys;print(sys.base_prefix)');C:/msys64/ucrt64/bin;$env:PATH"
$h = "$w/build/cpp/embedded/rutis-embedded-host.exe"
$p = "$w/packages"
$old = "$t/before/rutis-embedded-host.exe"
python -B cpp/bench/embedded_adaptive.py $h $p "$t/adaptive.json" --before $old --launches 3
python -B cpp/tests/embedded_cycles.py $h $p --count 10000 --output "$t/cycles.json"
python -B cpp/tests/embedded_graphs.py $h $p --rounds 50 --output "$t/reload.json"
~~~
