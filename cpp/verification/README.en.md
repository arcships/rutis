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
PASS Lean handle arithmetic and generated C++ header
10380 states generated, 2360 distinct states found, 0 states left on queue.
PASS native handle arithmetic
```

A mismatch reports `module_handles.hpp differs from Handles.lean`. After changing the arithmetic, regenerate the UTF-8 header with `lean --run cpp/verification/Handles.lean > cpp/src/module_handles.hpp`, review the diff and run the checks again.

## Proof scope and assumptions

- [Lean](Handles.lean) evaluates and emits C++ from the same arithmetic terms. Proofs cover the positive signed 64-bit range, round trips, page separation, exclusion of a foreign page and frame-local index arithmetic. The checker compares the generated header. The renderer, C++ compiler and atomic operations are trusted.
- The [host](../src/module.cpp) atomically allocates disjoint pages of 256 values to each call. Each loaded host image owns an independent sequence and refuses allocation on exhaustion. Page numbers are ephemeral. Handles cannot cross processes or host images and do not grant authorization.
- [TLA+](ModuleReload.tla) checks candidate isolation, rejected updates, publication and retention of active images with four images and three concurrent callers. The model specifies the transaction constraints. The implementation uses shared ownership. Native module regression tests and Linux host ASan and UBSan runs check the implementation separately. Dynamically generated machine code has no host sanitizer instrumentation.
- Full proofs for arbitrary C++ pointers, cross-function or field-level borrows, FTLC typing, incremental compilation and arbitrary graph migration remain open. Reload migrates explicitly saved state.
