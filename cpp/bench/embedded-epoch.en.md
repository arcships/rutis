# Weak target invalidation and memory reuse in V8

[中文](embedded-epoch.md) · [Host build](../embedded.en.md) · [Previous V4](embedded-weak.en.md)

> Historical experiment. To replay these steps, [restore the snapshot](../archive/README.en.md). See the [current scope](../../docs/design-cpp-transition-2026-12-31.en.md) for the maintained features.

**The 10 ms target was missed.** With default V5, disconnection and synchronous finishing took 6.68, 7.42 and 7.48 ms. The longest timed events across each complete run took 10.66, 10.87 and 17.07 ms. The three successful interruption runs reached 26.51 ms.

## Implementation and limits

- After an exact negative cross-heap trial, the [staged V8 marker](../archive/original/embedded/native/rutis-weak.inc) pauses concurrent marking and processes up to 2,048 candidates per step. It saves the owner and target of each eligible unmarked private old-generation slot in an [epoch journal](../archive/original/embedded/native/rutis-epoch.inc) before writing undefined. Referent storage still belongs to this marking epoch. Live slots, young objects, shared targets and registrations with unregister tokens stay on the regular path. The journal is limited to 2,048 blocks. If exhausted, the remaining work goes to V8.
- A second pass rechecks one block per turn and restores targets that have become live. Pending decisions wait for final roots, ephemerons and embedder marking. JS entry, cancellation, a different epoch or another GC restores pending slots and returns the work to V8. Addresses only remain valid until movement in this cycle. The prototype requires each isolate to remain on one Rutis owner thread.
- The [final safepoint](../archive/original/embedded/native/rutis-parallel.inc) still does work proportional to unresolved slots. Eight partitions check final mark bits, restore late survivors and record relocation slots. A serialized step schedules dirty registries. The engine retires the journal before movement and frees at most eight storage blocks per subsequent turn. Rollback restores pending entries synchronously. There is no hard time bound on arbitrary interruption points, native extensions, callbacks or scheduling.
- V8 transfers [retired page lists](../archive/original/embedded/native/rutis-pages.inc) only after pointer updating. Subsequent owner turns release one reservation or return up to 32 regular pages to the pool. Another collection or shutdown can synchronously drain the backlog. Registry cleanup and callbacks retain the previous 128-item budget. During automatic marking amidst cleanup, an empty main queue prompts concurrent workers to publish their remaining work before deciding whether to finalize.

## Workload and measurements

Windows x64, Intel Core Ultra X7 358H, 16 logical processors, Release builds, CPython 3.14.10, Microsoft libnode 26.15.0, a 2 MiB V8 semi-space limit and eight platform workers. V4 used the previously delivered binaries. V5 rebuilt libnode and the host. Both used the same CPython binary and installed packages. The [test plugins](../archive/original/tests/embedded_drain.py) constructed one cross-heap cycle, with 10M records, 1M observed targets and 1M additional cyclic subgraphs with aliases on each side. Python observed additional empty sets. JS selected every tenth record and used both WeakRef and FinalizationRegistry. The synthetic graph used actual PyPI humanize 4.12.1 and crc32c 2.9.post0 and npm semver 7.7.2 and @node-rs/crc32 1.10.6 for formatting, version parsing, CRC and update checks. A single 10M-node strongly connected component or 10M cross-heap edges were outside the workload.

The main table uses completed V4 runs v4a, v4b and v4e and the delivered builds final5a, final5b and final5c, each in a fresh process. V4 alternated with early V5. After filtering Python unpin hints, three consecutive V5 runs used the delivered binary. Median system CPU utilization ranged from 24.8% to 29.3% for V4 and 19.8% to 26.7% for the delivered V5. This shared workstation cannot isolate the effects of code changes. Timeouts were unchanged. Additional failures, variants and loaded runs are documented below and in the archive. Source replay matched. The rebuilt cache DLL and the timed libnode DLL had different SHA-256 hashes. Both hashes are recorded. The rebuilt copy also ran the native and 120,000-record integration checks.

The wall timers include native GC and instrumented host work during construction, trials, disconnection, callbacks and reload, including time off CPU. Nested intervals overlap. A busy owner does not imply a whole-process stop. Unmeasured queue time and service latency are outside this maximum. Cleanup runs from dropping the final root to callback verification and empty queues, including service calls and approximately 30 ms polling intervals. CPU sums all process threads. Times are ms unless noted. Columns give medians of per-run maxima or totals.

|  | V4 | V5 |
|---|---:|---:|
| Longest timed event | 22.58 | 10.87 |
| Maximum V8 GC | 22.07 | 10.66 |
| Maximum CPython GC | 4.65 | 4.08 |
| Maximum V8 trial | 9.71 | 9.26 |
| Maximum joint commit | 0.072 | 0.061 |
| Maximum drain including synchronous work | 22.58 | 7.42 |
| Maximum V8 callback turn | 17.76 | 10.19 |
| Maximum Python disposal batch | 10.04 | 9.53 |
| Record construction | 3,887 | 3,985 |
| Last root to disconnection | 921 | 1,055 |
| Last root to completion | 2,769 | 2,992 |
| Cleanup CPU | 5,359 | 5,625 |
| Peak process working set in MiB | 3,145.9 | 3,146.5 |
| Final working set in MiB | 657.6 | 659.0 |
| Final private memory in MiB | 670.1 | 671.7 |
| Threads while holding graph | 19 | 19 |

Each V5 run detached and rechecked 2,000,003 slots including host proxies in 978 nonempty batches per pass. Journal storage of 32,078,400 bytes (30.59 MiB) was freed over 123 turns. Journal use and the process high-water mark occurred at different times. Between 1,989 and 1,992 pages were returned later, in groups of at most 32, taking up to 3.46 ms per step. Clearing in the last major collection at disconnection took 2.71, 2.68 and 2.69 ms. The median of the maxima decreased about 52%. Completion took about 8% longer and cumulative CPU increased about 5%.

The worst per-run P99 was 0.761 ms for V8 trials, 0.131 ms for callback turns and 0.210 ms for Python disposal. The default callbacks use sets to check for duplicates. The third maximum occurred in a callback turn and the other two maxima during young collections at construction. Using preallocated byte tables with the same duplicate checks kept JS callback turns under 0.42 ms in three runs. Peak events were 9.80, 20.16 and 10.86 ms. CPython GC accounted for the second maximum. Only one run met the target.

Another variant allocated initial holey object storage of at least 4 MiB directly in old space for empty arrays. The first long young scan disappeared. Full-run maxima were 90.85, 16.25 and 18.09 ms. System CPU hit 100% repeatedly during the first collection. The archive retains this as a separate `pretenure-experiment.patch` for a fresh engine source directory. An earlier flat control omitted the extra subgraphs and batched registration. Its single-run maximum fell from 24.70 to 16.34 ms and completion increased from 2.20 to 2.40 s.

## Safety and regression tests

Successful complex runs checked identity and reachability under hidden roots. Both heaps received exactly 1,000,000 callbacks after release, with no early, duplicate, missing or surviving targets observed. Broken updates were rejected, the previous service remained callable and a valid replacement succeeded. The native test exercised partial cancellation and full rescue. It then added a late native root to just one of 32,768 objects. Both WeakRefs and its registration survived and the other 98,301 slots expired. Subsequent GC, registration and unregister checks passed.

The interruption test groups initial JS registrations into batches of at most 65,536 and reads all one million targets through a real service call while detachment is in progress. An early run saw a 1,650 ms CPython full collection after rollback. The host now omits an extra collection hint on temporary unpin only for exact dictionaries with another owner, at most eight entries and scalar keys and values. Other objects use the previous path. Reruns restored 206,843, 165,888 and 86,001 slots in 2.34, 2.01 and 1.03 ms. Each recorded one skipped request and no such full collection. V8 GC maxima were 26.51, 24.40 and 23.19 ms. System load varied substantially, so the original pause cannot be attributed exclusively to this hint. Interruption invalidates prior work and the retry can still cause an ordinary atomic collection.

The data retains failed attempts. Early V5 saw a 40.95 ms maximum under near-saturated CPU. Three additional V4 launches and three early V5 launches timed out linking the cycle, and one interruption test after the fix timed out on initial inspection. A separate development build also timed out linking the cycle. The first two successful interruption reruns preceded the explicit log assertion and were checked against the traces. The last run included the assertion.

CTest passed 33/33. Stress cases covered three and four heaps, concurrent writes, 10,000 cycles per direction and 50 reloads per language. These stress runs overlapped CTest and part of compilation and serve as correctness checks. Two passes over pinned archives reproduced 19 Node/V8 and four CPython source files byte for byte.

An additional 57,600 ordinary calls alternated the two versions. The table shows P50 / P95 in microseconds. Small-object medians rose and dense traversal medians at both lengths fell. Machine load was uncontrolled.

|  | Data | V4 | V5 |
|---|---|---:|---:|
| Python → JS | Small | 23.8 / 51.5 | 29.8 / 67.3 |
| Python → JS | 256 | 54.1 / 112.1 | 49.3 / 102.1 |
| Python → JS | 1,024 | 118.35 / 234.7 | 109.0 / 213.4 |
| JS → Python | Small | 34.65 / 80.5 | 39.3 / 105.0 |
| JS → Python | 256 | 46.1 / 117.0 | 37.7 / 96.7 |
| JS → Python | 1,024 | 49.9 / 114.7 | 46.9 / 112.6 |

## Reproduction

Run from the repository root using these [build requirements](../embedded.en.md). The script patches pinned engine sources and rebuilds them. Keep each executable with its own DLLs. For V4 replace `--require-v5` with `--require-v4`. Raw CSV timers are ns. Entries beginning with `@` are counters or diagnostics. Values with the suffix `-us` are microseconds.

```powershell
./cpp/embedded/verify.ps1
$d = Resolve-Path target/embedded-runtime
$exe = "$d/build/cpp/embedded/rutis-embedded-host.exe"
$env:RUTIS_PYTHON_HOME = python -c "import sys; print(sys.base_prefix)"
$env:Path = "$env:RUTIS_PYTHON_HOME;C:/msys64/ucrt64/bin;$env:Path"
python -B cpp/tests/embedded_drain.py $exe "$d/packages" "$d/epoch.json" --count 10000000 --weak 1000000 --complex --require-v5
python -B cpp/tests/embedded_drain.py $exe "$d/packages" "$d/interrupted.json" --count 10000000 --weak 1000000 --complex --batch-setup --interrupt
```
