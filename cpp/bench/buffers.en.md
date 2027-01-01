# Editing resident FTLC sources from an agent

[中文](buffers.md) · Windows x64 · FTLC 0.4.27

## What developers see

**Agents and host developers** build the [development host](project.en.md) from the repository root with `python -B cpp/project/build.py`. Use a trusted local controller and working tree. The [editor](../project/editor.py) can attach to the UTF-8 text streams of an existing `dev --project --stdio` process after reading its startup response. Use one client for both streams and finish each request before starting another.

Run this example in a clean test checkout. It writes `cpp/src/loader.cpp`, checks the live service result and restores the original text. Edits take old and new source fragments. JSON is used only to call the existing service interface.

~~~python
import json
import subprocess
from cpp.project.editor import Editor, EditError

p = subprocess.Popen(
    ["target/ftlc/project/rutis-project.exe", "dev", "cpp/examples/development", "--project", "--stdio"],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, encoding="utf-8")
try:
    assert p.stdout.readline().startswith("rutis> ")
    path = "cpp/src/loader.cpp"
    with Editor(p.stdin, p.stdout) as source:
        original = source.open(path)
        old, new = '? "host" : id', '? "builtin" : id'
        version = source.versions[path]
        print(source.edit(path, (old, new), version=version))
        try:
            source.edit(path, (new, old), version=version)
        except EditError as error:
            print(error)
        p.stdin.write('{"op":"status"}\n')
        p.stdin.flush()
        reply = json.loads(p.stdout.readline().removeprefix("rutis> "))
        print(reply["value"]["services"]["rutis/loader"])
        source.edit(path, (new, old))
        assert source.open(path) == original
finally:
    p.stdin.close()
    p.wait(timeout=10)
~~~

Observed standard output, including the intentional stale revision error. Timing varies.

~~~text
project applied buffered=1 revision=2 sync_us=93 durable=0 written=187 ir=1 functions=477 bound=463 calls=11369 generated=1 switched=1 callers=3 jit_bytes=65536 images=1 retired=0 literal_bytes=31 freed_literals=0 pins=10 pinned_bytes=40960 release_errors=0 refresh_us=0 read_us=0 open_us=0 us=5272 mode=body parsed=1 lowered=1 regions=1 reclaimed=0 ast_bytes=731248 shared_bytes=31836320 reason=none rutis::Host::status
@error stale-version
builtin
~~~

**Users of other editors** can read an open document. Windows denies a second writer or replacement until `source.close(path)`, context exit or process termination. The directory watcher continues to process other files.

**Plugin authors and deployment teams** need no changes to plugin code or service protocols. The regular host has no source editing channel. `rutis-project run --project` prints `rutis-host: unknown option --project`.

## Save semantics and limits

- `open` acquires a single-writer handle for a known `cpp/src/*.cpp` file and checks its bytes against the resident source. Use regular, single-link UTF-8 files up to 4 MiB with consistent LF or CRLF. BOM and newline style are preserved. Use LF in source fragments. Opening an already attached document reads its current revision.
- `edit` takes up to 64 unique matches and applies the replacements in order to one candidate revision. Commands are tab-separated text. The client escapes newlines, tabs and backslashes. Compilation starts only after all fragments match. Pass the saved `version` when applying a change based on an earlier read. After a conflict, reread the source before deciding how to edit it.
- The [compiler](../project/session.inc) recycles symbol table storage, reloads translation-unit scope and clears old lookup results. A blocking pipe reader wakes the owner thread. The reader holds at most one 8 KiB block and never executes project code.
- The [save path](../project/buffers.inc) takes a byte-range lock and writes synchronously after compilation and link validation, before switching entries. Equal-length changes write only the span between the first and last differing bytes. Size changes rewrite the suffix and truncate if needed. Open documents skip redundant reads from their own directory events. `written` counts actual bytes written. `sync_us` measures the file update already included in `us`.
- The default `durable=False` uses the Windows file cache. The file is written before each success response. `source.flush(path)` and `close` use `FlushFileBuffers` on dirty files. `Editor(..., durable=True)` forces a flush before every publication. In-place updates cannot guarantee atomicity across a crash or power failure.
- Context conflicts, compilation failures and file lock conflicts leave the old code published. Write errors trigger an attempt to restore the prior contents. If recovery or unlocking fails, `disk-recovery-required` means the file needs inspection. Further edits to that document are blocked. Existing [restrictions](project.en.md) on signatures, headers, multi-function edits and new types still apply.

Other client errors include the following messages.

~~~text
@error unknown-source
@error missing-context
@error ambiguous-context
@error cannot-open
@error disk-mismatch
~~~

## Measurements and reproduction

On Windows 11 x64, the [same script](ftlc_project.py) applies the [four-file, six-function mixed workload](project.en.md) to disposable copies of the real project on its own drive. Each run uses one process for 10,000 consecutive edits starting with the first change. There is no warmup, injected delay or outlier removal. Every live response passed. The test then checked the whole file through an independent read handle on every edit and reopened all four files after session close. All checks passed. Each edit parsed, compiled and published one function without a full fallback.

Time starts before the client formats and sends the edit and ends after the new response passes its assertion. It covers file writing, compilation, linking, switching and round trips. Startup, attachment, close, inference and external tool dispatch are excluded. In default mode startup took about 514 ms, opening and checking all four files took 18.48 ms, and the final flush, close and reread took 31.23 ms. The readback rows include the additional independent file comparison, which may hit the OS cache. Times are milliseconds. Percentiles use nearest rank.

| Method | <10 ms | Median | P95 | P99 | Max |
| --- | ---: | ---: | ---: | ---: | ---: |
| Previous file watcher | 610/10000 | 13.03 | 17.25 | 19.18 | 39.22 |
| Intermediate full write | 9986/10000 | 2.11 | 4.63 | 5.33 | 14.22 |
| Intermediate full write + flush | 9996/10000 | 4.70 | 7.11 | 8.00 | 17.35 |
| Final range write | 10000/10000 | 2.02 | 4.48 | 5.05 | 7.11 |
| Final range write + readback | 9991/10000 | 2.08 | 4.53 | 5.13 | 13.56 |
| Final range write + flush | 9998/10000 | 4.59 | 7.05 | 7.30 | 17.61 |
| Final range write + flush + readback | 9998/10000 | 4.65 | 7.09 | 7.34 | 17.66 |

- The watcher baseline is the previous 10,000-edit run. Both full-file write runs used an intermediate implementation. In the final default run, the median write was 12 bytes and took 0.026 ms. Median worker time excluding the file update was 1.762 ms. Live verification took 0.084 ms. Medians are independent. Mean host CPU time per edit was 2.16 ms versus 5.83 ms previously. The comparison includes the changes to parser caches and input wakeup.
- The slowest default edit was `Host::status` at step 4,555. Including independent readback, nine edits reached or exceeded 10 ms. With forced flushes, steps 1 and 9,319 took 17.61 and 10.25 ms respectively. Writing and flushing took 11.54 and 2.19 ms. There is no real-time scheduling guarantee.
- From edit 1,000 through 10,000 the default working set stayed within 175.891–175.902 MiB and private commit within 235.273–235.277 MiB. The forced-flush working set stayed within 175.887–175.930 MiB. Each run retired 9,994 AST revisions and code images, keeping six. JIT and pinned pages stayed at 112 KiB from edit 6. Additional distinct functions or escaping strings can still consume memory.
- In the output, `total_ms` includes live verification. `disk_checked_ms` also includes the independent comparison. For buffered edits `file_ms` measures the host file update and `worker_without_write_ms` excludes the file update. `slow_10ms` lists every slow edit.

~~~powershell
python -B cpp/tests/project.py --python
$bench = @("cpp/bench/ftlc_project.py", "--project-only", "--work-dir", "target/ftlc/project", "--phases", "--buffered", "--require-reclaim", "--no-warmup", "--runs", "10000", "--workload", "mixed")
python -B @bench --out target/ftlc/project/ranges.json
python -B @bench --durable --out target/ftlc/project/ranges-durable.json
~~~
