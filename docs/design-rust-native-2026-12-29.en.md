# Native Rust modules in the C++ host

[中文](design-rust-native-2026-12-29.md)

Experimental implementation · [#1525](https://github.com/arcships/rutis/issues/1525)

## Decision

Use the C++ host's transactional reload with a prebuilt cdylib per target. Authors explicitly select rust-native. Existing rust packages keep process isolation. Updates cannot change kinds. Only load trusted code. Invalid memory access or abort may kill the host.

## What developers see

- Authors run `rutis new textkit --kind rust-native` and see `created textkit (rust-native)`. On Windows x64, `rutis build` prints `built textkit (windows/x86_64)`. Missing Cargo produces `rutis: Rust build requires Cargo on PATH or CARGO`.
- With no other dependencies, integrators running `rutis add textkit@^1.0.0` see `textkit@1.0.0 rust-native (direct)` and `1 package(s)` on separate lines. `rutis invoke textkit.calls` prints `0`. A missing module reports `rutis-host: missing native Rust plugin: textkit, run build or install`.
- Embedders select `rust-native:textkit`. Inspect reports the backend as `rust-native`. The candidate receives a copy of the previous snapshot. If startup fails the old bindings stay live. A busy row reports `textkit: state busy, retry reload` from the core.
- Deployers run `rutis bundle` and unpack. `run.ps1 invoke textkit.read '[]'` prints `1`. Only explicit author builds use Rust tools.

## Departures from the master plan

A versioned C entry borrows a Module API 1 frame. There is no protocol session. The host provides synchronous calls, injection, events, isolation, cancellation and cleanup. Authors enumerate methods and config schemas. Values and snapshots use JSON. Never retain pointers, background threads or callbacks past unloading. Allocator ownership and Rust layouts stay private. Candidate startup migrates state or rejects unknown versions. Core serializes calls per instance and rejects cycles. The watcher defers reload during writes and retries automatically. External effects cannot be rolled back. State lives only in the current host. Remote clients use host nodes.

## Acceptance

Use [rust_native_workflow.py](../cpp/tests/rust_native_workflow.py) with real crates to check process identity, cross-language calls, reload during writes, schema migration, failed candidates and deployment without Rust tools. Run `python -B cpp/package_ftlc.py --native-demo-out target/rutis-native-demo` on a Windows author machine to export the demo.
