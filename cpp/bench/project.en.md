# Editing C++ functions in a running Rutis host

[中文](project.md) · 2026-12-28 · Experimental Windows x64 build

For direct agent edits over an existing local control stream, see [resident source editing](buffers.en.md). The measurements below cover the earlier file watcher implementation.

## What developers see

**Host developers and agents** run these commands from the repository root. Install Python 3.10+, Git, FTLC 0.4.27 and its matching sources as described in the [toolchain notes](resident.en.md). The build modifies a private copy only. The development host executes native code. Use a trusted worktree.

~~~powershell
python -B cpp/project/build.py
.\target\ftlc\project\rutis-project.exe dev cpp/examples/development --project
~~~

In [loader.cpp](../src/loader.cpp), change `? "host" : id` in `Host::status` to `? "builtin" : id` and save. The next `status` request returns `"builtin"` for `services["rutis/loader"]`. No registration or edit protocol is required. In this observed log, `us` measures the compiler thread in microseconds.

~~~text
project applied ir=1 functions=477 bound=463 calls=11369 generated=1 switched=1 callers=3 jit_bytes=65536 images=1 retired=0 literal_bytes=31 freed_literals=0 pins=10 pinned_bytes=40960 release_errors=0 refresh_us=9067 read_us=9053 open_us=8915 us=6722 mode=body parsed=1 lowered=1 regions=1 reclaimed=0 ast_bytes=731248 shared_bytes=31836320 reason=none rutis::Host::status
~~~

`mode=body` reparses one body. `mode=full` runs the complete driver. `parsed` counts entries into the FTLC body parser, `lowered` counts functions lowered to IR and `ir` counts backend visits, including runtime functions. `generated` and `switched` count project functions emitted and published. `callers` counts distinct direct callers. `regions` counts functions with a new revision in the current snapshot. `reclaimed` counts retired revisions. `ast_bytes` measures live revision arena use, including parser temporaries. `shared_bytes` measures shared arena use. Neither covers separately allocated baseline AST storage, heap containers, unused capacity or JIT pages. Use working set and private commit for process memory.

`images` counts live JIT functions and `retired` counts replaced images. `literal_bytes` and `freed_literals` track live and cumulatively retired local literal bytes. `pins` and `pinned_bytes` count distinct stable contents and their page commitment. `jit_bytes` includes both live function pages and pinned pages. `release_errors` counts failed page releases. `refresh_us` covers notification handling up to compiler submission, including `read_us` for reading files and comparing snapshots. `open_us` counts file open time within the snapshot.

Set `$env:RUTIS_FTLC_INDEX='Value::size'` before startup to inspect matching entries and their direct project callees on stderr after successful builds. A path fragment or `*` also works. The numbers after paths are line numbers.

~~~text
cpp/src/value.cpp:104 bound rutis::Value::size
  -> rutis::Value::is_array@cpp/include/rutis/value.hpp:51
  -> rutis::Value::is_null@cpp/include/rutis/value.hpp:49
  -> rutis::Value::is_object@cpp/include/rutis/value.hpp:50
~~~

`bound` indicates a matched native entry. Changes must still pass link checks. `rebuild` requires rebuilding the development host. These two failures came from an invalid expression and a two-function save in `supervisor.cpp` with one unbound function. Both retained the last published code.

~~~text
project rejected ir=0 functions=477 bound=463 calls=11369 generated=0 switched=0 callers=0 jit_bytes=65536 images=1 retired=0 literal_bytes=31 freed_literals=0 pins=10 pinned_bytes=40960 release_errors=0 refresh_us=590 read_us=582 open_us=530 us=182584 mode=full parsed=3146 lowered=0 regions=0 reclaimed=0 ast_bytes=0 shared_bytes=0 reason=fragment-diagnostic compile-error
project rejected ir=2944 functions=477 bound=463 calls=11369 generated=2 switched=0 callers=0 jit_bytes=65536 images=1 retired=0 literal_bytes=31 freed_literals=0 pins=10 pinned_bytes=40960 release_errors=0 refresh_us=2131 read_us=1980 open_us=1396 us=315575 mode=full parsed=3208 lowered=3455 regions=0 reclaimed=0 ast_bytes=0 shared_bytes=0 reason=outside-body rebuild-required unbound rutis::Impl::supervise
~~~

A syntax error prints the FTLC file, line, column and diagnostic, then a line ending in `compile-error`. Fix it and save again. Even whitespace changes outside function bodies can produce `rebuild-required declarations cpp/src/loader.cpp`. Incompatible changes to the function set, static data, exception types or symbols also require a rebuild. Stop the development host and repeat the two commands above. Restarting an existing build replays disk changes against the embedded sources.

**Plugin authors and deployment teams** have no plugin, service protocol or configuration changes. Ordinary builds leave this feature off. Running `rutis-project run --project` prints `rutis-host: unknown option --project`. The example configuration supplies an empty plugin list. A real project directory can be used instead.

## Resident state and invalidation

The [builder](../project/build.py) and [FTLC source patches](../project/frontend.py) build the native entry catalog and embedded compiler together. Run the complete build when upgrading. Project calls keep runtime helpers out of line so replacements can resolve them. Normal release builds are unaffected.

- The [worker](../project/engine.cpp) keeps the lexer input, AST, type tables, per-translation-unit lookup environments, function signatures and global use summaries. This build includes the 19 sources in `cpp/src` and a development interface stub. Startup counted 3,208 body parses, 3,455 lowerings and 2,944 backend visits. The project has 477 reachable entries, 463 native bindings and 11,369 direct project call sites. Setting `$env:RUTIS_FTLC_VERIFY='1'` tests relocations for each bound original body at startup. This run printed `project check linked=463 failed=0`.
- The [session](../project/session.inc) finds the unique body enclosing the change. The [parser](../project/parse_fragment.inc) tokenizes, parses and checks it in its existing scope, reusing declarations and types. The backend emits code for the same ABI. The [call graph](../project/incremental.inc) updates outgoing edges and the corresponding reverse index. Callers use stable entries. A whitespace edit can generate and switch zero functions after fingerprint comparison.
- [Body storage](../project/lifetime.py) groups expressions, statements, local variables, transient types and overload probes by revision. Types and symbols retain their declaration identities. Translation units store differences from a common symbol table. Each parse uses a private copy of the lookup caches. After publication the session retires the prior revision, frees temporary IR and trims the input suffix. The baseline snapshot and the latest typed body and literals of each edited function remain resident.
- [Scope handling](../project/fragment_scope.inc) can reuse unchanged simple conditional groups, local classes and destructors, and default-initialized static objects with their initialization guards. Exception analysis compares propagation through ordinary calls, protected code and handlers. Regressions check that changes outside a local class preserve its identity and that an invalid destructor is rejected.
- The fast path needs one bound definition in `cpp/src/*.cpp` with compatible signature, global uses and exception effects. Headers, multi-function edits, new template instances, changed directives or local type definitions, and explicit static initializers can still trigger full checks. Diagnostics are retried against the edited source. Rejection keeps the old running code and the next save rebuilds the compiler state. There is no object layout migration.
- The [linker](../project/link.inc) builds and relocates candidate pages and seals code read-only and executable. The sole application thread waits in the development loop outside callbacks. Future calls use stable dispatch entries. After the entire batch passes validation, all entries switch before the old pages are freed. Their low addresses can be reused. An unchanged body keeps its image. Failed batches discard speculative pages and newly staged pins while keeping the prior entries.
- [Literal analysis](../project/literals.inc) traces all uses of each FTLC IR `StrAddr`, including private spills and reloads. A literal shares the replaceable code page only if every use is known to consume its bytes locally. This includes the fixed FTLC runtime's copying, appending and comparison operations. Raw pointer returns, unknown callees and missing evidence lead to content-based interning on separate read-only pages until process exit. Distinct escaping contents can still grow memory use.
- The standalone `--project` CLI executes replaceable project code only on the owner and loads no application-supplied native plugins. The regular C++ host runs native plugins on workers. In `--resident`, service calls separately pin the executable mapping in use. The active `main`, `run` and asynchronous signal entry points are protected. Editing them can require a rebuild. Running replaceable code on arbitrary background native threads is unsupported. The 64 MiB cap covers the live code and pinned pages after a switch. Restart if the cap or low address space is exhausted. Compilation pauses the development loop and crashes in published native code can still terminate the process.
- The [watcher](../project/engine.cpp) uses asynchronous `ReadDirectoryChangesW`. It rearms before reading changed paths. Overflow, unknown names and directory changes trigger a full reconciliation. Retries are reserved for temporarily unreadable or empty files. File signals wake the host directly. Following activity a high-resolution one-shot timer requests a standard input check after 0.5 ms. Ordinary waits remain available as a fallback. The system-wide timer resolution is unchanged.

## Measurements and reproduction

Windows 11 x64, experimental FTLC 0.4.27. The [script](ftlc_project.py) reads, edits, writes and atomically replaces source files in a disposable copy of the real C++ project. A directory event wakes the host. After compilation and publication, the script requests and asserts the new response in that same process. Timing begins before the source read and ends after the assertion. There is no warmup, injected delay or trimming of slow samples. Host startup, model inference, agent planning and outer tool dispatch are excluded. Each run uses one process. P95 and P99 use nearest rank. Times are in milliseconds. CPU is the mean host CPU time per edit.

The `mixed` workload cycles through six functions across four source files, one function per save. `Host::status` changes a branch constant and response text. `Core::Impl::call` changes an error message while preserving a local destructor. `invoke` and `Value::size` alternate caller and callee changes. The last two steps check the exception path in `request` and a static object and exception in `Value::items`. The first change to `invoke` adds the actual call used for the final check.

The baseline uses the previous 1,000 samples. Run A used the system temporary directory on drive C. Run B used a presized buffer for sequential reads and moved the initial directory reconciliation before readiness. It ran on the project's drive D. Both long runs include 10,000 consecutive edits starting with the first save, using identical edit and verification logic. The implementation and disk path both changed, so the comparison does not isolate either effect.

| Mixed edits | <50 ms | Median | P95 | P99 | Max | Mean CPU |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Baseline | 983/1000 | 46.03 | 47.39 | 50.80 | 61.04 | 6.38 |
| A, system temp | 9985/10000 | 13.69 | 19.00 | 21.93 | 114.34 | 6.29 |
| B, workspace drive | 10000/10000 | 13.03 | 17.25 | 19.18 | 39.22 | 5.83 |

| Host (MiB) | Initial WS | WS at 1,000 | Final WS | Peak WS incl. startup | Final private commit | Final JIT (KiB) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Baseline | 172.51 | 185.56 | 185.56 | 235.54 | 244.64 | 10004 |
| A, system temp | 172.34 | 175.61 | 175.57 | 235.61 | 234.94 | 112 |
| B, workspace drive | 172.32 | 175.70 | 175.67 | 235.65 | 234.94 | 112 |

| Run B | <50 ms | Median | P99 | Max |
| --- | ---: | ---: | ---: | ---: |
| `call` | 1667/1667 | 13.72 | 16.81 | 31.36 |
| `invoke` | 1667/1667 | 12.90 | 15.91 | 28.03 |
| `items` | 1666/1666 | 12.41 | 15.21 | 18.50 |
| `request` | 1666/1666 | 14.78 | 17.59 | 39.22 |
| `size` | 1667/1667 | 12.16 | 14.91 | 24.11 |
| `status` | 1667/1667 | 12.17 | 20.11 | 28.37 |

- All 20,000 live checks passed. Each edit parsed, lowered, generated and switched one function with zero full passes, periodic compactions or page release errors. Run B's slowest edit was `request` at step 551. Reading and comparing the source took 21.65 ms and the compiler worker took 13.71 ms.
- Run A had 15 edits at or above 50 ms. File reading was the longest of reading, compilation and verification for ten of them. Step 4,590 took 114.34 ms, including 79.32 ms for reading and comparing. The worker alone took 81.17 and 50.27 ms at steps 4,589 and 4,591. Other machines and other saves can exceed 50 ms.
- The median from editing the file through publication in B was 11.85 ms. Live verification took 1.33 ms. Medians were 0.84 ms for editing, 7.00 ms for opening the source, 7.18 ms for reading and comparing including opening, and 3.92 ms for the worker. Baseline worker and verification times were 3.59 and 17.38 ms. Medians are independent and notification can overlap the save. Startup in B took 546 ms.
- In both runs, JIT commitment stayed at 112 KiB from step 6 through step 10,000. That comprises 60 KiB for six live images and 52 KiB for 13 pinned literal pages. Each run retired 9,994 AST revisions and the same number of code images, including 415,315 bytes of local literals. The remaining images held 252 bytes of local literals. Shared arena use was 31,829,728 bytes throughout. From step 1,000 on, B's working set ranged from 175.656 to 175.703 MiB and private commit from 234.938 to 235.191 MiB. Neither showed sustained growth with repeated edits to this set of functions.

- [Regressions](../tests/project.py) cover arena sizes over 136 consecutive saves, adding and removing cross-file call edges, semantic error recovery, conditional preprocessing, local types, static objects, line shifts and restart replay. A live Python plugin kept its PID and generation while its counter returned 1, 2 and 3. Additional regressions exercise a returned `const char*` across image replacement, matching contents at all pinned addresses, blocked edits to a signal handler and rollback of a mixed batch.

~~~powershell
python -B cpp/project/build.py
python -B cpp/tests/project.py --python
python -B cpp/bench/ftlc_project.py --project-only --phases --workload mixed --no-warmup --runs 10000 --require-reclaim --work-dir target/ftlc/project --out target/ftlc/project/workspace.json
~~~

`--require-reclaim` includes `--require-body`. Each response assertion must pass. Each edit must parse, lower, generate and switch exactly one function. The script also checks revision counts, page release errors, retirement counts, stable pin allocation and an upper bound on JIT bytes. `slow_50ms` lists every edit taking 50 ms or longer. Omit `--work-dir` to test the current code in the system temporary directory. Use `--force-full` instead to force full checks.
