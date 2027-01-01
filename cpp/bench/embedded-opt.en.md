# Resource use and performance of embedded Rutis packages

[中文](embedded-opt.md) · [Build, examples and compatibility](../embedded.en.md) · [Design](../../docs/design-embedded-packages.en.md)

> Historical experiment. To replay these steps, [restore the snapshot](../archive/README.en.md). See the [current scope](../../docs/design-cpp-transition-2026-12-31.en.md) for the maintained features.

Measured on Windows x64, GCC 16.2 Release, CPython 3.14.10 and Node 26.15.0. Use trusted code only. With just one service per language there is no benefit from sharing. Many services with matching dependencies can save memory by sharing an interpreter. Independent requests can run in batches. Both options are disabled by default.

## What developers see

**Assembler** — Merge the relevant entries into the existing runtimes section. Keep the project's rows and injection declarations.

~~~json
{
  "runtimes": {
    "pypkg": {"modules": {
      "words": {"root": "a", "module": "humanize", "share": "helpers", "batch": true},
      "moreWords": {"root": "a", "module": "humanize", "share": "helpers"}
    }},
    "jspkg": {"modules": {
      "versions": {"root": "a", "module": "semver", "batch": true}
    }}
  }
}
~~~

In one prepare pass words and moreWords share a Python subinterpreter, thread and module cache. The grouping key also includes the language and canonical root. Install distinct versions in separate directories. Module globals are visible across the group and a slow call delays other members. Use this for stateless packages that make no outgoing service calls. Such a call fails with `shared package cannot call other services`. Omit share to keep the default isolation.

**Plugin author** — The caller still needs an injected service. A provider enabling batch publishes `__rutis_many`. Existing functions and third-party sources stay unchanged.

- In Python, `rutis.call_many("versions", "major", [["3.2.1"], ["7.0.1"]])` returns `[3, 7]`.
- In Node, `rutis.callMany("words", "intcomma", [[1000], [2000]])` returns `["1,000", "2,000"]`.

The host routes and queues the batch once, then executes a single public method in order. Method and row shapes are checked before execution. Errors include `unknown batch method`, `expected batch argument list` and `expected up to 1024 argument lists`. Execution stops on a thrown exception. Previous effects remain. There is no per-item timeout or isolation and result conversion can also fail. Prefer small independent operations.

**Operator** — Candidates use fresh environments and failed loads preserve the running services. Refreshing only one group member gives it a separate environment. Other members retain their cache. Refresh all members together to restore sharing. Additional instances and individual restarts get private environments. Use process adapters for fault containment or packages incompatible with subinterpreters.

## Scaling

The [scaling benchmark](embedded_scale.py) starts each configuration three times. Half the aliases use humanize 4.12.1, half use semver 7.7.2. Every alias is invoked and verified. Each cell shows median time to ready in ms / median process tree working set after calls in MiB.

| Services | Separate environments | Shared per language | Existing subprocess adapters |
|---:|---:|---:|---:|
| 2 | 193.30 / 63.18 | 200.04 / 63.38 | 426.06 / 141.00 |
| 8 | 434.17 / 124.51 | 198.37 / 63.85 | 445.05 / 143.12 |
| 16 | 747.81 / 205.18 | 199.84 / 64.93 | 488.11 / 145.66 |
| 24 | 1056.95 / 285.59 | 202.16 / 65.87 | 523.56 / 146.28 |

With 24 services, these configurations used 40, 18 and 30 threads, 296.07, 42.58 and 153.01 MiB of private bytes, and 1, 1 and 3 processes respectively. Summed working set can count shared pages more than once. Repeated aliases of two packages cannot predict costs for 24 distinct dependency trees. Snapshots do not establish peak usage or long-term stability.

## Processing 500 inputs per request

The [batch benchmark](embedded_batch.py) uses four isolated environments with sharing off. It varies inputs, invokes semver.major or humanize.intcomma and verifies all 500 results. Each of five launches warms up and runs five rounds with alternating order. Each cell shows 25-sample medians in ms. The first number covers the calling plugin's loop, cross-language round trips and actual computations. The second measures the full external request including stdio, polling, constructing inputs and converting results. The host calls `host.poll(10ms)` before checking stdin.

| Batch size | Python → Node internal / end-to-end | Node → Python internal / end-to-end |
|---:|---:|---:|
| 1 | 22.052 / 43.046 | 24.804 / 46.521 |
| 8 | 4.308 / 17.232 | 5.563 / 17.049 |
| 64 | 1.474 / 15.263 | 2.776 / 16.779 |
| 500 | 0.835 / 13.736 | 2.014 / 16.674 |

At size 500, nearest-rank P95 was 1.187 / 2.831 ms inside the plugins and 14.785 / 17.336 ms end-to-end for the two directions. Median working set was about 85 MiB across the groups. Windows process CPU counters are too coarse for individual short samples.

## Keeping individual calls

[Alternating old and new hosts](embedded_compare.py) ran five launches per version with sharing and batching disabled. Interpreter threads now receive service jobs directly while Core retains queuing, binding, cycle checks and completion. Each launch measures five groups of 500 sequential calls per direction and returns a single result per group. This differs from the vector workload above. Reload time includes a file write, explicit refresh and first verified call. The dev watcher's 500 ms delay is excluded.

| Median | Before | After |
|---|---:|---:|
| Python → Node per 500 calls, ms | 45.406 | 40.889 |
| Node → Python per 500 calls, ms | 45.937 | 45.341 |
| CPU per 5,000 calls, ms | 312.50 | 234.38 |
| Warm working set, MiB | 84.15 | 83.92 |
| Python edit to verified result, ms | 62.477 | 62.292 |
| JS edit to verified result, ms | 77.849 | 77.813 |

Individual calls improved modestly. An earlier scheduling run showed only about 2% and 3% improvement by direction. CPU figures varied across launches, ranging from 172 to 375 ms in the five optimized runs. Reload times barely changed.

## Reproduction

Prepare dependencies per the [build guide](../embedded.en.md). The first command writes results.json, scale.json and batch.json. For the additional comparison, set `$old` to the original executable with its matching libnode.dll beside it.

~~~powershell
./cpp/embedded/verify.ps1 -Benchmark
$w = "target/embedded-runtime"
$new = "$w/build/cpp/embedded/rutis-embedded-host.exe"
python -B cpp/bench/embedded_compare.py $old $new "$w/packages" "$w/compare.json"
~~~
