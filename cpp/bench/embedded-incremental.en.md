# Cross-language reads and incremental collection

[中文](embedded-incremental.md) · [Build and isolation](../embedded.en.md) · [Live writes](embedded-stable.en.md)

> Historical experiment. To replay these steps, [restore the snapshot](../archive/README.en.md). See the [current scope](../../docs/design-cpp-transition-2026-12-31.en.md) for the maintained features.

## What developers see

**Plugin developer**　Use ordinary `rutis.call` between embedded plugins. Python dicts and lists, JS plain objects and arrays retain their identity. Each write runs on the owner. Returning a reference to its creator restores the original object. Size and access pattern do not change this contract.

~~~python
def run():
    a = list(range(256))
    b = rutis.call('sink', 'change', a)
    return [a is b, a[4]]
~~~

~~~js
exports.change = a => {
    a[4] = 777
    return a
}
~~~

Python returns `[True, 777]`. The regression also interrupts an iterator after four reads, has an independent writer change element five and resumes the same iterator. Both directions read `777`. Iteration does not provide a transaction. Concurrent increments use `rutis.atomic_add` or `rutis.atomicAdd`. Overflow reports `expected safe integers`. Earlier successful writes survive a later exception. Explicit `"views": false` and batch calls retain their value contracts.

**Host developer**　Old handles continue to access the original instance after reload. New calls use the replacement. The C++ test keeps the only root, shuts the host down, follows links across three retired VMs and drops the root. It prints `PASS C++ anchor across three retired heaps and final release`. Remote export still reports `live view requires an in-process call`.

**Operator**　Set `RUTIS_GC_LOG` to a local CSV path to append phase, elapsed nanoseconds and thread hash. Use a fresh directory per run. Native callbacks record samples in a per-thread buffer. Lanes flush between jobs. A burst above 1,024 buffered events produces a `lost` row and the summary rejects the trace with `incomplete GC trace in <path>`. Leave the variable unset for ordinary use.

## Implementation and limits

- [Read windows](../embedded/views.hpp) copy bounded scalar data. The proxy still identifies the original object. Before a synchronous call, try up to 16 short scalar fields or up to 1,024 dense int32 elements. Each read checks the waiting epoch and object version or uses an atomic validity flag on a private JS page. Writes and returning to the caller revoke the window. The same cleanup covers exceptions, aliases and retained proxies. A CPython iterator resumes at the same index on invalidation. Large arrays, mixed types, accessors and sparse inputs can use the existing proxy fallback.
- [Scheduling](../src/native.cpp) separates the inbox notification from the result notification. Posting work wakes only the owner. Reused JS proxies still poll libuv. New external references, explicit collection, cyclic components and periodic checks schedule an event-loop job. At idle collection the previous job's temporary WeakRef hold ends even if an empty turn skipped its microtask checkpoint.
- [The collector](../embedded/views.cpp) coordinates strongly connected components. [Node](../embedded/node.cpp) indexes up to 64 exports per slice. Indexes store only IDs and edges. Dispatch, mutation, retirement and local GC invalidate them. Lanes recheck revisions at commit. Joint trials start at 128 candidates per owner. Other batches, C++ handles and in-flight calls count as roots. Stalled batches can grow to 65,536. A single Python/Node pair uses WeakMap ephemerons, starting at 512 Python roots and backing off during active writes. Owners release their own native handles.
- There is no V8 heap snapshot, heap profiler or full heap edge table. JS still uses a local `node:inspector` session without a listener to inspect entry functions and same-script closure scopes. It follows ordinary data properties, Map, Set, new globals and properties of exported functions. Detected accessors, opaque objects, pending timers or exhausted budgets defer a trial. The WeakMap regression moves a root to a function property and checks the remaining live ring after the others disappear.
- **Use trusted plugins with traceable graphs.** Native addon slots, closures in dependency modules, modified builtins, background threads and resurrection in finalizers may hide references. An invisible root can lead to premature disconnection. Persistent opacity can also prevent reclamation. Use separate processes or explicit copies for those cases. Tests cover three to five independent interpreters of two languages plus C++ roots. No third managed language was tested. Each batch can still enumerate the handle table. One large object, the final joint step and VM-local GC can cause long pauses.

## Measurements

Windows x64, Core Ultra X7 358H, Release, CPython 3.14.10, Node 26.15.0. The plugins import unmodified PyPI humanize 4.12.1 and npm semver 7.7.2 and check every result. These are single-machine observations subject to scheduling noise.

### Call latency

Each cell shows P50 / P95 in µs. The three versions are the original adaptive policy, previous live proxy and current build. The original could copy small records and 256-element arrays. It already used live proxies at 1,024. Independent hosts rotate per case with five timed groups after warmup. Timings include routing and package computation and exclude input construction and stdio. The final column gives median peak working sets in version order. GC logging is off during call benchmarks. Under default scheduling the 9,600 calls per version consumed a total of 1,578, 3,172 and 1,234 ms of host CPU respectively. Windows process CPU sampling resolution was about 15.6 ms and the intervals include group overhead.

**Default scheduling**　Three launches per case, 54 launches and 28,800 samples.

| Direction | Input | Original | Previous | Current | Peak working sets MiB |
| --- | --- | ---: | ---: | ---: | ---: |
| Python → Node | record | 55.50 / 204.00 | 85.30 / 254.30 | 42.15 / 127.20 | 63.9 / 65.4 / 64.8 |
| Python → Node | 256 | 101.85 / 258.30 | 391.35 / 632.70 | 106.60 / 253.20 | 63.4 / 64.9 / 64.5 |
| Python → Node | 1024 | 702.85 / 1129.50 | 777.35 / 1273.20 | 270.30 / 495.20 | 64.7 / 64.6 / 64.8 |
| Node → Python | record | 100.05 / 284.30 | 139.95 / 352.60 | 59.90 / 214.00 | 66.0 / 65.3 / 66.9 |
| Node → Python | 256 | 74.70 / 248.30 | 496.90 / 850.50 | 94.75 / 221.70 | 64.7 / 67.8 / 66.1 |
| Node → Python | 1024 | 594.80 / 1070.50 | 751.05 / 1655.40 | 107.00 / 459.00 | 71.8 / 67.9 / 67.0 |

**CPUs 0–3 only**　Four launches per case, 72 launches and 38,400 samples. This restriction applies only to the controlled run. The host does not set affinity by default.

| Direction | Input | Original | Previous | Current | Peak working sets MiB |
| --- | --- | ---: | ---: | ---: | ---: |
| Python → Node | record | 54.75 / 109.20 | 87.30 / 185.20 | 36.40 / 324.60 | 64.0 / 64.8 / 64.5 |
| Python → Node | 256 | 68.70 / 256.00 | 258.50 / 476.20 | 79.40 / 453.90 | 63.6 / 65.0 / 64.8 |
| Python → Node | 1024 | 518.55 / 2293.00 | 535.35 / 1950.40 | 139.80 / 261.90 | 64.5 / 64.9 / 64.8 |
| Node → Python | record | 74.05 / 146.10 | 99.30 / 462.70 | 49.80 / 124.10 | 65.9 / 65.6 / 66.8 |
| Node → Python | 256 | 83.60 / 179.40 | 329.40 / 625.00 | 61.10 / 151.20 | 64.8 / 67.7 / 66.2 |
| Node → Python | 1024 | 593.70 / 1544.70 | 581.75 / 903.50 | 98.50 / 376.80 | 71.5 / 68.0 / 67.2 |

All six default-scheduling medians and P95s improved over the previous live proxies. Medians beat the original policy for small objects and 1,024-element traversals. Traversing 256 elements still cost about 5% and 27% more than the original in the two directions. On four CPUs the Python-to-Node small-object P95 exceeded the previous version and the 256-element P95 exceeded the original. These tests cover specific shapes and provide no tail latency bound.

### Concurrent edits, failures and reload

Two writers run 10,000 atomic increments each per round. Five regular rounds plus mutual edits, reload and rebinding yield 320,000 verified sequence numbers, 1,280 rejected overflows and 17 error cases across both owners. Reload overlapped both writers by 249 and 242 ms. A bad candidate preserved the service. Old references remained writable after successful replacement. Separately each direction measured 50 reloads including retained-reference checks plus five joint replacements. All thread counts returned to baseline. Resources include extra checks. Peak denotes the process high-water mark.

| Workload | Owner | Regular round or reload with check P50 / P95 ms | CPU ms | Working set start / peak / end MiB | Private start / end MiB | Threads start / end |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| writers | py | 248.00 / 292.00 | 3359.4 | 85.9 / 100.6 / 84.1 | 66.2 / 60.6 | 21 / 21 |
| writers | js | 339.00 / 376.00 | 3593.8 | 85.9 / 107.7 / 95.8 | 65.7 / 73.7 | 20 / 20 |
| reload | py | 79.74 / 207.56 | 9359.4 | 60.5 / 100.4 / 74.7 | 35.4 / 48.8 | 15 / 15 |
| reload | js | 139.04 / 210.56 | 9890.6 | 61.8 / 90.3 / 67.4 | 40.5 / 46.7 | 15 / 15 |

### Reclamation and pauses

Both old and new run 96 rings each of ppp, pjp, jpj, pjpj, jjj and pjpjp. Each p is a Python interpreter and each j a Node environment. Multi uses 256 per shape. Repeat runs nine trials of 64 across three shapes. Weak probes first check retained roots and then their release. Two mixed shapes also replace a participant. Polling at about 100 ms includes idle delays, retries and probes. The final observed live count was zero for every run.

| Workload | Rings | Joint attempts | Joint P50 / P95 ms | First convergence P50 / P95 ms | After release P50 / P95 ms | Total CPU ms | Highest working set MiB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| old | 576 | 34 | 188.08 / 335.69 | 650.08 / 774.56 | 609.47 / 832.20 | 8218.8 | 139.48 |
| new | 576 | 29 | 0.22 / 1.43 | 299.33 / 355.30 | 303.00 / 1067.88 | 2062.5 | 99.55 |
| multi | 1536 | 41 | 0.26 / 1.94 | 517.85 / 680.51 | 363.28 / 771.13 | 2968.8 | 99.25 |
| repeat | 576 | 49 | 0.15 / 0.69 | 316.10 / 344.00 | 587.42 / 1107.53 | 3484.4 | 98.85 |

**P95 / maximum per phase in ms.** Joint measures wall time from entry of the first participating lane into final scan through return, including unsuccessful attempts. Trace measures one coordinator turn including backoff checks, slicing, waiting and any joint phase. Native measurements use V8 prologue/epilogue callbacks and CPython gc.callbacks. They include automatic and requested collections. Intervals can overlap and should not be added. A dash indicates no joint scan. Unpaged and cycles compare the two-VM path before and after batching with 10,000 rings per direction. Both verify two, one and zero live rings in order. The call and multi-instance timings preceded the final two-VM batch size and retry interval adjustment. Cycles, writers, reload and the integration tests use the final build.

| Workload | Joint | Trace | V8 | CPython |
| --- | ---: | ---: | ---: | ---: |
| old | 335.69 / 512.58 | 297.77 / 512.67 | 4.36 / 9.63 | 3.09 / 6.84 |
| new | 1.43 / 1.45 | 11.42 / 29.11 | 7.71 / 11.11 | 4.06 / 6.08 |
| multi | 1.94 / 2.99 | 8.81 / 46.87 | 7.57 / 10.91 | 3.44 / 5.79 |
| writers | — | 3.10 / 3.93 | 6.05 / 12.10 | 2.95 / 7.28 |
| reload | — | 14.67 / 69.32 | 8.67 / 25.89 | 4.46 / 69.26 |
| unpaged | — | 13.23 / 100.50 | 3.12 / 47.59 | 2.74 / 10.87 |
| cycles | — | 17.85 / 55.07 | 6.94 / 28.14 | 6.05 / 26.14 |
| repeat | 0.69 / 0.95 | 9.38 / 36.45 | 6.22 / 32.63 | 3.25 / 5.59 |

Across the same 576 rings, joint P95 fell from 335.69 ms to 1.43 ms and coordinator P95 from 297.77 ms to 11.42 ms. Highest working set fell about 29%. Individual V8 and CPython GC P95s rose. Event counts, triggers and heap states differ. The joint improvement does not imply faster native GC. Median convergence after the last release improved, although the three-Node case still took about 1.07 seconds. V8 native events fell from 382 to 144 and their summed durations from 776.2 to 454.6 ms. CPython fell from 262 to 150 events and from 289.5 to 176.0 ms. Different VMs can collect concurrently, so these sums do not measure a host-wide pause.

Pair batching reduced the longest observed trace from 100.50 to 55.07 ms. P95 increased from 13.23 to 17.85 ms and total CPU from 7.13 to 12.22 seconds. Repeated local collections remain costly. Each pair variant ran once. Scheduling, heap size and collection frequency also changed, so the difference cannot be attributed solely to the batch limit.

Building 10,000 rings per direction took 11268.58 and 9509.33 ms with 12218.8 ms total CPU across the two trials. The pair path still runs local V8 collection inside an ephemeron trial.

## Reproduce

Keep matching DLLs with the two earlier hosts from the [original adaptive policy](embedded-adaptive.en.md) and the [previous version](embedded-stable.en.md). For the old GC comparison add identical probes to the previous version. In the archive, build the adaptive and stable baselines separately, then add `monitor.patch` to stable for the timed host. Set `$original`, `$previous` and `$timed` to their respective executable paths. To measure only the current build, omit `--timed-before` and the three-version commands. Each GC workload writes separate JSON and CSV files.

~~~powershell
$w = "target/embedded-repro"
$t = "target/embedded-measurements"
pwsh -NoProfile -File cpp/embedded/verify.ps1 -Work $w
$env:Path = "$(python -c 'import sys;print(sys.base_prefix)');C:/msys64/ucrt64/bin;" + $env:Path
$h = "$w/build/cpp/embedded/rutis-embedded-host.exe"
$p = "$w/packages"
python -B cpp/bench/embedded_gc.py $h $p $t --timed-before $timed
python -B cpp/bench/embedded_adaptive.py $h $p "$t/unbound.json" --focus --long-dense --compare-auto --before $previous --original $original --launches 3
python -B cpp/bench/embedded_adaptive.py $h $p "$t/focused.json" --focus --long-dense --compare-auto --before $previous --original $original --launches 4 --cpus 0 1 2 3
~~~
