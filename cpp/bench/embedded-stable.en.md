# Live writes and cycle collection across embedded services

[中文](embedded-stable.md) · [Build and isolation](../embedded.en.md) · [Previous baseline](embedded-adaptive.en.md)

> Historical experiment. To replay these steps, [restore the snapshot](../archive/README.en.md). See the [current scope](../../docs/design-cpp-transition-2026-12-31.en.md) for the maintained features.

> Historical measurements. [Read performance and incremental GC](embedded-incremental.en.md) supersedes the snapshot collector and call timings below.

## What developers see

**Plugin author**　Between embedded services, ordinary `rutis.call` arguments and results retain native identity for exact Python dicts and lists, JS plain objects and arrays. Empty, small, large, sequential, random, aliased and forwarded inputs use the same write contract. Sending a reference back to its creator restores identity. The other side receives a Python MutableMapping or MutableSequence, or a JS Proxy. Packages that check exact builtin types may need explicit copies.

~~~python
def check():
    x = {'n': 41}
    y = rutis.call('sink', 'bump', x)
    return [x is y, x['n']]
~~~

~~~js
exports.bump = x => {
    rutis.atomicAdd(x, 'n', 1)
    return x
}
~~~

The Python result is `[True, 42]`. Python writers can use `rutis.atomic_add(x, 'n', 1)`. Each operation runs on the original owner. Ordinary `x.n++` and `x['n'] += 1` perform separate reads and writes. Use the atomic API for concurrent increments. Keys must be existing strings or nonnegative array indices. Operands and the sum must be integers within ±(2⁵³−1). Out-of-range operations report `expected safe integers`. Missing fields report `missing graph key`. A failed addition leaves the old value intact. If a later exception says `python after write`, other callers still see the successful write of 123. Multiple operations do not form an implicit transaction.

**Host developer**　Use `view_get`, `view_set` and `view_add` on exported mutable handles. After host shutdown, the C++ test follows links across three retired interpreters, calls `view_add(c,"n",2)` and gets `42`. The weak handle expires after releasing the last root. Output is `PASS C++ anchor across three retired heaps and final release`. C++ trees created by `rutis::view` remain read-only. Writes return `read-only C++ view`. Arbitrary C++ raw pointers and shared_ptr cycles are outside the collector.

**Integrator and operator**　Omit `views` for the default. Explicit `"views": false` requests value calls for ordinary inputs. Batches keep their existing value contract. Explicitly published handles remain handles. Process export reports `live view requires an in-process call`. A queued object request that cannot start within two seconds is cancelled with `live view owner busy`. Core has a separate service deadline. Failed reload preserves the old service. Successful reload creates a new generation. Old handles stay on the original VM and do not automatically migrate state into new code. Only run trusted plugins in process.

## Implementation and limits

- The [bridge](../embedded/views.cpp) prefetches sequential scalars only while the owner waits on an outgoing call. Writes, invocation changes and resuming the owner invalidate cached reads. Prefetch checks JS property descriptors without invoking getters. Byte borrowing and immutable text have separate contracts.
- When two [VM lanes](../embedded/packages.cpp) wait on each other they only process data requests. A cancelled, unclaimed request cannot write later. Retired producers retry consumer GC notifications with backoff when the last reference outlives the first notification.
- [Collection](../embedded/views.cpp) first tries independent CPython/V8 pairs. Other strongly connected components coordinate at idle points. CPython counts internal references through exact builtin containers. V8 uses in-memory heap snapshots to distinguish normal roots from a temporary pin array. The bridge records sparse edges and writes no heap files. Reachable paths, extra C++ handles, in-flight operations and unclassified references keep objects alive. It removes only bridge edges judged unreachable, drops trial handles and wakes local collectors. The owner performs actual release.
- The tests cover three to five independent instances of GIL-enabled CPython and Node. A third managed language, arbitrary extension objects, background mutations and resurrection in finalizers have not been validated. V8 profiler reachability is experimental. A busy or incomplete scan or an exceeded budget retains objects for retry. Per V8 environment the limits are 65,536 exports, 65,536 proxies and eight million edge visits. Python permits 262,144 edges and 1,048,576 reverse walk steps. Persistently exceeding a budget may retain objects indefinitely.
- Multi-heap collection pauses the participants. The collector tries to defer a full walk during writes, retrying even under continuous writes after about two seconds. Windows peak working set includes temporary heap snapshots and VM allocators. Zero surviving objects does not imply all pages have returned to the OS.

## Measurements

Windows x64 Release, CPython 3.14.10, Node 26.15.0. The plugins import unmodified PyPI humanize 4.12.1 and npm semver 7.7.2. These observations on one machine are not latency bounds.

### Calls

Alternating old and new automatic policies, three fresh launches per case, five timed groups after warmup. Both directions together used 72 launches and 17,760 timed calls. Plugin timings include package computation and exclude input construction and stdio. This comparison preceded the final adjustment to multi-heap pin release. The read workloads do not build cross-heap cycles.

| Direction and operation | Old P50 / P95 µs | Live P50 / P95 µs | Median peak working set, old / new MiB |
| --- | ---: | ---: | ---: |
| Python → Node small object | 90.40 / 192.50 | 116.20 / 260.70 | 63.68 / 64.88 |
| Python → Node traversal 256 | 125.70 / 344.60 | 487.05 / 812.70 | 63.15 / 63.69 |
| Python → Node sparse 4096 | 362.20 / 609.00 | 346.70 / 614.40 | 64.03 / 64.66 |
| Python → Node one read 1024 | 142.90 / 291.00 | 156.90 / 271.10 | 63.99 / 64.43 |
| Python → Node traversal 1024 | 939.90 / 1265.00 | 944.40 / 1250.00 | 64.08 / 64.56 |
| Python → Node text 1 MiB | 95.00 / 245.70 | 102.95 / 213.30 | 64.93 / 65.33 |
| Node → Python small object | 78.35 / 186.80 | 139.95 / 279.20 | 66.11 / 65.72 |
| Node → Python traversal 256 | 127.85 / 279.10 | 459.05 / 883.90 | 64.92 / 66.25 |
| Node → Python sparse 4096 | 285.90 / 542.50 | 310.10 / 706.30 | 65.14 / 65.27 |
| Node → Python one read 1024 | 131.60 / 280.30 | 139.45 / 306.60 | 64.36 / 65.11 |
| Node → Python traversal 1024 | 1014.50 / 1642.20 | 1028.50 / 1725.60 | 67.48 / 67.64 |
| Node → Python text 1 MiB | 187.90 / 422.60 | 208.15 / 483.40 | 61.26 / 61.44 |

Short dense arrays used to be traversed locally on a copy. They incur the largest penalty. Arrays of 1,024 elements already used live proxies and changed much less.

### Concurrent writes, failures and reload

| Owner | Regular median ms | Reload overlapping both writers ms | CPU ms | Working set, initial / peak / final MiB | Threads, initial / final |
| --- | ---: | ---: | ---: | ---: | ---: |
| Python | 247 | 254 | 2750.0 | 75.5 / 89.1 / 75.8 | 19 / 19 |
| Node | 268 | 278 | 3718.8 | 79.4 / 100.5 / 87.1 | 19 / 19 |

The [writer test](../archive/original/tests/embedded_writers.py) runs a Python and a JS writer on separate VM lanes. It checks every returned sequence number, ordinary fields and final totals. Cases include mutual writes, shared owners, invalid candidates, reload during writes, reading old handles and rebinding. Both sides also deliberately overflow and continue writing. The median covers five regular rounds of 10,000 additions per writer, including package work, field writes and errors. CPU includes the entire scenario and generation changes.

Across the tests, 320,000 atomic increments completed and 1,280 concurrent overflow attempts were rejected. Another 17 failing requests were checked. Each direction had 50 reloads with retained handles, one failed candidate and five two-sided reloads. Reload timings include loading and the first verification of the old object.

| Reloaded | P50 / P95 ms | Threads, initial / max / final | Working set, initial / final MiB |
| --- | ---: | ---: | ---: |
| Python | 110.46 / 256.73 | 15 / 17 / 15 | 60.9 / 76.2 |
| Node | 136.92 / 158.37 | 15 / 17 / 15 | 61.6 / 67.7 |

### Native rings

In the [multi-heap test](../archive/original/tests/embedded_multi.py), P and J denote independent CPython and Node instances. A separate Python driver links them. Each shape builds 256 real rings. Each VM retains a different ring. The test checks that other rings disappear, verifies identity, then drops the external roots. J-P-J and P-J-P-J also exercise failed and successful reload. The test does not manually force GC. Time to zero measures the interval from the last clears to the first all-zero probe, including 100 ms polling intervals and queueing. CPU covers the entire scenario.

| Ring | Build ms | Time to zero ms | CPU ms | Working set, initial / peak / final MiB | Threads, initial / final |
| --- | ---: | ---: | ---: | ---: | ---: |
| P-P-P | 94.871 | 141.426 | 93.8 | 47.5 / 48.0 / 48.0 | 14 / 14 |
| P-J-P | 124.987 | 449.106 | 984.4 | 76.6 / 120.9 / 79.1 | 19 / 19 |
| J-P-J | 121.354 | 557.583 | 2375.0 | 82.9 / 141.3 / 93.1 | 19 / 19 |
| P-J-P-J | 201.429 | 758.512 | 2156.2 | 89.5 / 140.4 / 95.3 | 21 / 21 |
| J-J-J | 177.886 | 972.193 | 1625.0 | 89.4 / 134.8 / 93.2 | 19 / 19 |
| P-J-P-J-P | 214.656 | 543.157 | 1312.5 | 97.1 / 142.3 / 100.8 | 22 / 22 |

The final probes returned zero for all 1,536 rings. Nine further runs of 64 rings exercised delayed release of the final temporary pins. The two-VM test added 10,000 rings per direction. Build times were Python → Node 11.69 s, Node → Python 11.90 s. Both ended at zero.

## Reproduction

Run from the repository root. Set `$old` to the previous executable with its original DLLs alongside for the comparison. Verification and stress tests require only the current build.

~~~powershell
$w = "target/embedded-repro"
$t = "target/embedded-stable"
New-Item -ItemType Directory -Force -Path $t | Out-Null
pwsh -NoProfile -File cpp/embedded/verify.ps1 -Work $w
$env:Path = "$(python -c 'import sys;print(sys.base_prefix)');C:/msys64/ucrt64/bin;" + $env:Path
$h = "$w/build/cpp/embedded/rutis-embedded-host.exe"
$p = "$w/packages"
python -B cpp/tests/embedded_writers.py $h $p --count 10000 --rounds 5 --output "$t/writers.json"
python -B cpp/tests/embedded_multi.py $h $p --count 256 --output "$t/multi.json"
python -B cpp/tests/embedded_cycles.py $h $p --count 10000 --output "$t/cycles.json"
python -B cpp/tests/embedded_graphs.py $h $p --rounds 50 --output "$t/reload.json"
python -B cpp/bench/embedded_adaptive.py $h $p "$t/comparison.json" --before $old --compare-auto --launches 3
~~~
