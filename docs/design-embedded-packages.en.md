# CPython and Node.js packages in the C++ host

[中文](design-embedded-packages.md)

> Historical experiment. To replay these steps, [restore the snapshot](../cpp/archive/README.en.md). See the [current scope](design-cpp-transition-2026-12-31.en.md) for the maintained features.

## Decision

An opt-in CMake build produces rutis-embedded-host using the existing Core, configuration, service routing, cycle checks and reload transactions. Keep py and node for protocol 5 child processes. Only trusted packages should run in process. By default each instance generation gets a CPython 3.14 subinterpreter or a full libnode environment with its own thread and module cache. Install dependencies in separate directories with pip --target and npm install --prefix. Use immutable roots in deployment and switch roots for dependency changes.

Core owns admission and completion. It submits package calls directly to the executor on Service. Lifecycle tasks keep their usual scheduler. With explicit sharing, RuntimePlan::instantiate_grouped reuses an executor within one prepare pass for the same language, canonical root and group. Shared services execute serially and cannot call other services. This avoids deadlocks invisible to per-plugin cycle detection. Partial refresh replaces only the selected packages and preserves the old module cache for remaining siblings. Refresh the whole group together to restore sharing. Extra instances and individual restarts get fresh environments.

## Departures from the master plan

pypkg and jspkg use RuntimePlan::instantiate in process. There is no external language SDK, session handshake or remote listener. The injected rutis.call routes through Context. Discover public functions and convert positional arguments and results directly between the CPython C API, Node-API and rutis::Value. Embedded services use [Live writes and multi-heap GC](../cpp/bench/embedded-stable.en.md). Mutable containers retain their native owner regardless of size. The owner serializes individual operations. The [native collector](../cpp/bench/embedded-nativegc.en.md) uses patched CPython and Node/V8 builds on Windows x64. V8 marks ordinary roots, closures, private fields and native references. CPython follows traversal slots under the interpreter lock. The host propagates reachability across idle turns and validates handle counts and owner revisions before cutting edges. Live C++ values and pending calls keep their targets alive. Each idle lane advances [incremental marking](../cpp/bench/embedded-slices.en.md). V8 uses its incremental marker and write barriers. CPython keeps trial counts and container cursors in a separate table and releases the interpreter lock between slices. Exhausting the budget preserves progress. Plugin execution, unpins and reloads invalidate a previous decision. Uncertain trials retain objects. [Large-graph reclamation](../cpp/bench/embedded-drain.en.md) batches array premarking, confirmed live weak slots, eligible Python references, callbacks and free pages. The [dense weak-reference experiment](../cpp/bench/embedded-weak.en.md) prechecks roots and stages marking before commit. [V8 weak target retirement](../cpp/bench/embedded-epoch.en.md) uses reversible detachment and rechecks marks in batches during the staged epoch. JS entry or a conflicting collection restores the pending slots. The final safepoint resolves late marks before relocation. Page release and registry cleanup then progress on owner turns. [V8 closure and relocation](../cpp/bench/embedded-closure.en.md) processes weak map dependencies in batches, limits ordinary old space candidates per major cycle and commits integer Set storage in chunks. Root validation, pointer repair for the selected pages and general allocation remain synchronous. The plugin interface is unchanged. Call deadlines and GC pauses are measured separately. [V8 scheduling](../cpp/bench/embedded-yield.en.md) slices concurrent young marking, prepares eligible integer Set tables and checks bitmap ranges at final closure. Queued calls wait for slot restoration. Marking can continue on later idle turns. Allocation, final closure and reentry may still block. Pending registrations can still be cancelled. Python rechecks external references before breaking cycles in bounded, closed subgraphs. A local Python cycle spanning pages can wait for a full collection. User finalizers can block the owning lane. Byte views retain storage and its owner. C++ vectors can move into the host, CPython exports writable bytearrays and Node retains fixed V8 backing stores. Final release runs on the original lane. A retired environment with outstanding views still serves field operations and reclamation. Service calls go to the new generation. Configuration and external protocols keep their original encodings. Prefer processes for incompatible native extensions, threading, exclusive process state or forced termination. Failed initialization preserves the running service. Import side effects are outside the transaction.

## What developers see

### Plugin author

For an object with `n` equal to 41, `rutis.atomic_add(x, "n")` in Python or `rutis.atomicAdd(x, "n")` in JS returns `42` and changes the original. On a string field the error contains `expected safe integers`. A failed addition leaves the previous value intact. If the function throws later, prior writes remain visible.

An installed package alone is sufficient. To compose services, Python can call `rutis.call("versions", "major", "2.3.4")` and receive `2`. Only injected services are accessible.

With `"batch": true` on the provider, Python's `rutis.call_many("versions", "major", [["3.2.1"], ["7.0.1"]])` returns `[3, 7]`. In JS, `rutis.callMany("words", "intcomma", [[1000], [2000]])` returns `["1,000", "2,000"]`. More than 1024 rows return `expected up to 1024 argument lists`. Rows run in order. Exceptions stop the batch and earlier side effects remain.

Pass `bytearray(1024)` in Python, `Buffer.alloc(1024)` in Node or move a C++ byte vector. Resizing a borrowed Python bytearray raises `BufferError: Existing exports of data: object cannot be re-sized`. Sending a view to stdio or a process adapter reports `shared buffer requires an in-process call`. See [sharing rules and tests](../cpp/bench/embedded-native.en.md).

### Assembler

`pypkg:words` reads root and module from runtimes.pypkg.modules.words. Missing settings report `missing package settings: words`. Empty exports report `no public functions: words`.

Use the same `"share": "helpers"` on trusted stateless services to share an environment. Module globals are shared. An outgoing service call from such a package reports `shared package cannot call other services`. See [measurements and limits](../cpp/bench/embedded-opt.en.md).

### Operator

A host built with stock engines rejects a new cross-heap cycle with `cross-heap cycles require the native GC build`. The native regression checks hidden handles and reports `jpj native retained, mutated, released` for the mixed three-heap case. Maintainers can run `ctest -V -R embedded-drain` to check nested cycles and weak callbacks with the same plugin API. On success the script ends with `PASS 120000 4096 [0, 4096, 0, 0] [0, 4096, 0, 0]`.

See the [experiment](../cpp/embedded.en.md) for commands and output. The regular rutis-host does not link either engine.
