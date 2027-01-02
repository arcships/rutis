# Rust process plugins for the C++ host

[中文](design-rust-plugin-runtime-2026-12-29.md)

Experimental implementation · [#1525](https://github.com/arcships/rutis/issues/1525)

## Problem and decisions

Previously only a standalone probe registered rust:. Compile one plugin and its Cargo dependencies into a target-specific executable. Distributing binaries keeps Cargo out of the host, installer and file watcher. Process isolation avoids a shared Rust dynamic library ABI. Trust requirements match native executables.

## What developers see

- Authors run `rutis new textkit --kind rust` and see `created textkit (rust)`. In the project, run `rutis build`, then `rutis publish` prints `published textkit@1.0.0`. Missing tools produce `rutis: Rust build requires Cargo on PATH or CARGO`. Build again after editing sources.
- Assemblers run `rutis add textkit@^1.0.0` and see `textkit@1.0.0 rust (direct)` and `1 package(s)`. For `rutis: no compatible package: textkit (^1.0.0)`, ask for a build for this platform. Running `rutis invoke textkit.read` prints `1`.
- Embedders add the row `{"id":"text","name":"rust:textkit"}`. The host finds the binary by module name or uses runtimes.rust.binaries. Missing artifacts report `rutis-host: missing Rust plugin: textkit, run build or install`.
- Deployers extract the output of `rutis bundle` and run the host with the plugin and dependency metadata. No Rust toolchain is required. Use trusted registries only.

## Rules, compatibility and departures from the master plan

Use protocol 5 and pluginApi 3 over a loopback channel. Each instance owns its Rust state and explicitly declared methods. Core drives injection and lifecycle. Requests execute independently without a single stack. This supports JSON data and local channels only. Existing Rust dylibs and direct WebSocket endpoints are outside scope. C++ nodes remain the remote hosts. Windows launches a private image to permit replacement. Rust state starts fresh after a binary upgrade. Unrelated edits reuse the process. Releases are versioned per platform with locked content digests. Only explicit build invokes Cargo. Authors update Cargo.lock when changing crate dependencies.

## Implementation and acceptance

Test the Rust SDK, C++ adapter and package tools with real crates, C++ and Python in one project. Exercise calls in both directions, isolated state, rollback, live updates and offline deployment.

Run [rust_workflow.py](../cpp/tests/rust_workflow.py) on Windows x64. Only the author needs Rust. The consumer excludes cargo, rustc and rustup, isolates caches and records tool launches. Tests cover unicode-segmentation, semver, serde_json, wrong argument types, panics, concurrent pending requests, independent tenants, rejected candidates and corrected releases. Reproduce the installed SDK checks with `python -B cpp/package_ftlc.py --rust-demo-out target/rutis-rust-demo`. See the [guide](../cpp/rust.en.md).
