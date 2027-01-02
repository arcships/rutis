# Memory safety checks for C++ modules

## What developers see

**Plugin authors** using `ftlc-native` get `compile-error` for five FTLC diagnostics covering addresses of locals returned from functions, dangling views, use after move, implicit resource copies that would free twice, and iterator invalidation. A rejected edit keeps the previous module running. Detection depends on FTLC's diagnostics. Load only trusted native code.

On every backend a `Module::Value` lasts for one callback. Use `ctx.save(value)` to store data and `ctx.state()` to obtain a fresh handle on the next call. A handle from another call, a negative handle or an unallocated slot reports `invalid or stale module value`. Raw pointers remain borrowed. Never retain string addresses, callbacks or host pointers.

**Host maintainers** can run these commands from the repository root with Lean 4.19.0, Java and TLC 1.7.4. CI pins tool digests.

```sh
python -B cpp/verification/check.py /path/to/tla2tools.jar
c++ -std=c++20 cpp/verification/handles.cpp -o handles
./handles
```

Successful runs include these lines.

```text
PASS Lean Handles.lean -> module_handles.hpp
PASS Lean Contracts.lean -> contracts.hpp
10380 states generated, 2360 distinct states found, 0 states left on queue.
9639 states generated, 2889 distinct states found, 0 states left on queue.
PASS native handle arithmetic
PASS native contract predicates
```

A mismatch reports `module_handles.hpp differs from Handles.lean`. After changing the arithmetic, regenerate the UTF-8 header with `lean --run cpp/verification/Handles.lean > cpp/src/module_handles.hpp`, review the diff and run the checks again.

## Proof scope and assumptions

- [Lean](Handles.lean) evaluates and emits C++ from the same arithmetic terms. Proofs cover the positive signed 64-bit range, round trips, page separation, exclusion of a foreign page and frame-local index arithmetic. The checker compares the generated header. The renderer, C++ compiler and atomic operations are trusted.
- The [host](../src/module.cpp) atomically allocates disjoint pages of 256 values to each call. Each loaded host image owns an independent sequence and refuses allocation on exhaustion. Page numbers are ephemeral. Handles cannot cross processes or host images and do not grant authorization.
- [TLA+](ModuleReload.tla) checks candidate isolation, rejected updates, publication and retention of active images with four images and three concurrent callers. The model specifies the transaction constraints. The implementation uses shared ownership. Native module regression tests and Linux host ASan and UBSan runs check the implementation separately. Dynamically generated machine code has no host sanitizer instrumentation.

## Compiler checks and graph migration

**Plugin authors** use ordinary C++ on `ftlc-native`. FTLC tracks actual arguments, borrowed results, field offsets and `Module::Value` kinds through direct calls on the typed AST. This example passes.

```cpp
using V = rutis::Module::Value;
struct PairZ { V a,b; };
V take(PairZ& p) { return std::move(p.a); }
void use(PairZ& p,rutis::Module& ctx) {
    take(p);
    ctx.reply(p.b);
}
```

Changing the last statement to `ctx.reply(p.a);` gives `rutis: use of moved field in 'p' at byte 0`. Assigning the field restores access. Returning a borrow of local storage from x gives `rutis: borrowed result escapes local storage in 'x'`. Passing a string to `ctx.number` gives `rutis: incompatible value kind for Module::number`. Storing a shorter-lived address in an output parameter, field or aggregate result can give `rutis: borrowed storage would outlive its owner`. The outer host may show only `compile-error`. The host checks dynamic kinds at use time and can report `expected integer`. A rejected reload leaves the previous instance running.

Declare the schema in `ctx.defining()`. Version 2 renames `count` to `score` and adds `bonus` with a default of 9. Supply numbers, booleans and null references as JSON literals and strings as plain text. References are nullable.

```cpp
ctx.version(2);
ctx.graph_field("Node","score","integer",nullptr,"count");
ctx.graph_field("Node","bonus","integer","9");
ctx.graph_field("Node","next","ref:Node");
```

On first start create a graph with `ctx.graph("a")` and a reference with `ctx.link("b")`. Insert or replace a node with `ctx.set_node(g,"a","Node",fields)` and commit with `ctx.save(g)`. Read a copy of the fields with `ctx.node(g,"a")` or `ctx.follow(g,ref)`. On reload the host migrates by ID in a temporary table before starting the candidate and validating the commit. Errors include `dangling or mistyped graph reference: a.next` and `unmapped graph field: a`. The [GRAPH example](../tests/checked_modules.py) exercises cycles, sharing and rollback. The combination of `$rutis_graph`, `root` and `nodes` is reserved for graph snapshots. Plain snapshots keep their existing semantics.

**Release maintainers** see these lines in `source-modules`.

```text
PASS incremental = clean native image, (reused, generated) (0, 8) (1, 7) (0, 8)
PASS field ownership, alias, branch, loop, borrow escape and SDK typing
PASS cyclic graph, alias, defaults, rename, failed save and rollback
```

The counts vary by source and target. Installation tests for pip, npm and archives require both successful execution and rejection of invalid arguments by the bundled compiler. End users need no Lean, Java or system C++ toolchain.

## Verification boundaries

- [Contracts.lean](Contracts.lean) proves interval conflicts, projection chains, branch joins, writes, the borrow escape decision and known and deferred kind checks. [FTLC](../ftlc/ownership.inc) and the [host](../src/module.cpp) use the [generated predicates](../src/contracts.hpp). Joins preserve possibly moved ranges. Frame depths govern output and aggregate borrows. Lean proves transitivity and the maximum-depth join. The analyzer checks two loop iterations. Earlier block exits, indirect writes and complex alias chains can still give missed or spurious diagnostics. It rejects recursive reference effects, depth over 64 and over a million expression visits per entry point. Indirect calls, exotic aliasing, pointer arithmetic, data races and full C++ semantics remain outside the proof.
- The [incremental backend](../ftlc/incremental.inc) runs the full module front end and linker. It reuses relocation-free single-block integer leaves with identical full keys. Each host retains at most eight modules of up to 1 MiB each and stages entries in private directories for the bundled compiler. The single-function and batch equivalence proofs assume valid entries from a deterministic backend, complete keys and trusted contents. Tests compare real machine code byte for byte.
- For [migration](../src/module_graph.inc) Lean proves preservation of node IDs and edges on payload conversion and retention of the old graph on failure. Edges correspond by previous field identity. TLC explores all graphs of three nodes with one outgoing edge each, including interleavings of staged migration and reads. The implementation supports multiple edges. Native addresses, arbitrary pointers, file handles and graphs rewritten by plugin code are outside the topology theorem.
- The trusted base includes FTLC parsing, lowering, argument mapping and machine code generation, C++ traversal, key construction, serialization and commit, and the Lean expression printer. CI compares generated headers, checks native predicates exhaustively on small domains and tests behavior. Regenerate with `lean --run cpp/verification/Contracts.lean > cpp/src/contracts.hpp`. A mismatch reports `contracts.hpp differs from Contracts.lean`.

## Protocol checks for a C++ release

**Host maintainers** run the [nine original Rust protocol families](../../specs) with Java 21 and TLC 1.7.4. The release workflow pins the jar and runs every configuration, including all mutations. Keep each `expected.txt` and [implementation binding](bindings.tsv) in sync. From the repository root, with an existing full CMake build and Lean 4.19.0 on PATH, run

```sh
python -B cpp/verification/protocols.py /path/to/tla2tools.jar target/tla
python -B cpp/verification/check.py /path/to/tla2tools.jar --report target/tla/native.json
python -B cpp/acceptance.py target/cpp --tier full --all --out target/cpp-evidence
```

Example output from TLC and the native checks follows. State counts of failing runs can vary with exploration order.

```text
PASS call-lifecycle/call-healthy ok expected ok states=1155 exit=0
PASS call-lifecycle/call-mut-late-reply-twice violated:SettlesAtMostOnce expected violated:SettlesAtMostOnce states=229 exit=12
PASS NativeTransaction/cancel violated:Drained
PASS CallCompletion/retry violated:Once
```

**Release reviewers** get one log per configuration, action names, input digests and a summary in `switch-review.json`. For example, a missing executable yields `missing protocol executable` in `ctest_issues.protocols`. The 240 cases include 109 clean runs and 131 counterexamples (111 invariant violations, 13 deadlocks, 7 liveness failures). We retain the failing variants as negative controls. Some describe alternative policies. The C++ tests check the intended observable behavior, such as rejecting a wait cycle or completing a call once. Several exploration bounds or mutations can exercise the same regression. The table links to those checks. It provides no proof that C++ refines the models or that every model action replays identically on a live transport.

Each platform must produce passing CTest output for all linked behaviors. [CallCompletion](CallCompletion.tla) covers a throwing callback, a late result, retained cancellation and grant cleanup. [NativeTransaction](NativeTransaction.tla) covers two writers, cancellation before a writer exits, snapshot admission, commit, rejection and retirement. Sibling progress checks that an independent action stays enabled. The release check also requires the image and graph models, the nine C++ mutations and the Lean header checks. The release workflow runs TLC once on Linux, then checks the implementations on Windows x64 and Linux and macOS x64/arm64.

**C++ integrators** may opt into prefix matching with `ListenerOptions::prefix` on `Context::listen`. The default is exact matching. On the owner thread, `host.revoke_peer("pipe","device")` drops that peer and rejects queued and future handshakes on the same listening route with close code 4003. The route remains available to other peers. Revocation lasts until host shutdown. An invalid route or empty peer ID raises `expected a listening route and peer ID`.
