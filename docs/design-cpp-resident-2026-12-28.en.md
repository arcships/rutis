# Edit C++ files and reload on save

[中文](design-cpp-resident-2026-12-28.md)

> Historical experiment. To replay these steps, [restore the snapshot](../cpp/archive/README.en.md). See the [current scope](design-cpp-transition-2026-12-31.en.md) for the maintained features.

Experimental implementation · [#1523](https://github.com/arcships/rutis/issues/1523)

## Problem and decision

Wrapping C++ in an extra message requires escaping, lets disk and memory diverge and loses unsaved edits on restart. Developers and agents use their editor, patches or Git directly. The host reads files and reports results without rewriting them. There are no target identifiers, message formats or revision preconditions to learn.

## What developers see

### Host owners and assemblers

Enable explicitly in a trusted Windows x64 project. From the root of the prebuilt bundle or after [building](../cpp/bench/resident.en.md), run the following command. The complete startup output follows.

```powershell
.\target\ftlc\resident\rutis-host-ftlc.exe dev cpp/resident/example --resident
```

```text
reloaded transform.cpp #1 eval(3)=6 eval(-2)=-4
reloaded unavailable.cpp #2 absent.get verified
resident: running
```

### Plugin authors and agents

Change 2 to 3 in [transform.cpp](../cpp/archive/original/resident/example/transform.cpp) and save. State starts at zero. eval reads and step stores its result. No controller is required.

```cpp
constexpr int transform(int x, int state) {
    return 3 * x + state;
}

static_assert(transform(0, 7) == 7);
```

```text
reloaded transform.cpp #3 eval(3)=9 eval(-2)=-6
```

Now change `== 7` on line 5 to `== 9`. The following diagnostics appear. The rejected file stays on disk and version 3 remains live. Fix the assertion and save again.

```text
transform.cpp:5:15: error: static assertion failed
  5 │ static_assert(transform(0, 7) == 9);
    │               ^^^^^^^^^^^^^^^^^^^^ false: 7 == 9

1 error
rejected transform.cpp (running #3) compile-error
```

Editing `const char* unavailable()` in [unavailable.cpp](../cpp/archive/original/resident/example/unavailable.cpp) changes the actual missing-service diagnostic suffix. The shared version count is informational. Rejections go to stderr and leave row status intact. These examples assume version 3 is live.

| Literal diagnostic | Remedy |
| --- | --- |
| `rejected transform.cpp (running #3) file unavailable` | Restore a deleted or unreadable file. |
| `rejected transform.cpp (running #3) expected 1..65536 bytes` | Save a complete file within the size limit. |
| `rejected transform.cpp (running #3) unexpected NUL` | Remove NUL bytes and save as UTF-8. |
| `rejected transform.cpp (running #3) incomplete read` | Check file access and save again. |
| `rejected transform.cpp (running #3) compile-error` | Follow the FTLC location to fix the signature, syntax or assertion. |
| `rejected unavailable.cpp (running #3) expected literal suffix` | Return a string literal stored in the module. |
| `rejected unavailable.cpp (running #3) service absent already exists` | The diagnostic probe requires an unregistered absent service. Use the sample configuration. |
| `rejected transform.cpp (running #3) jit-not-permitted` | Dynamic code is unavailable. Use the ordinary build. |
| `rutis-host: unknown option --resident` | Use the FTLC development executable in dev mode. |

### Deployers

Keep the ordinary executable. Releases, configuration, protocol 5 and SDKs stay unchanged. The experimental edit and snapshot requests, JSONL example and editing client have been removed. Tools using them should save the file directly. Optional `--stdio` still accepts the original service and management operations and sends reload logs to stderr.

## Rules and implementation

- Watch only the two named files next to the selected configuration. Either may be absent on startup. The default transform returns x and the default diagnostic remains intact. Restart reads saved files and resets runtime state. Deleting or corrupting a file leaves its active version in place.
- The [watcher](../cpp/archive/original/resident/watch.cpp) uses Windows directory notifications, waits briefly for writes to settle, deduplicates by content and rescans once per second as a fallback. Files publish independently. A second read before commit discards a candidate superseded during compilation.
- [Embedded FTLC](../cpp/resident/compiler.cpp) compiles the changed self-contained file with a fixed signature. The owner waits synchronously. The service probe checks actual Host::call dispatch and the diagnostic probe checks absent.get. Ordinary C++ static assertions can check domain expectations. Failed checks restore the previous entry. Each native call pins its machine code. After a swap the old mapping is released when its last caller returns. Arbitrary ABIs, object layout migration, isolation and crash recovery remain unsupported.
- [Black-box tests](../cpp/archive/original/tests/resident.py) cover standalone use, exact diagnostics, saves and atomic replacement, state, recovery, restart and a Python consumer. The [benchmark](../cpp/archive/original/bench/ftlc_iteration.py) times writing the file through receiving the verification result.
