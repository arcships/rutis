# Retired C++ experiments

[中文](README.md) · [Decision record](../bench/architecture-audit.en.md) · [Current build](../README.en.md)

These sources retain the implementation and counterexamples from before the split. The current host, FTLC SDK, default CI and plugin protocol have no dependency on them.

| Historical experiment | Current path |
| --- | --- |
| [Custom V8 and CPython collectors](original/embedded/native) | Opt into stock engines for trusted code. The bridge rejects cross-heap cycles. Ordinary plugins can run in separate processes. There is no 10 ms pause guarantee |
| [Preemption, migration and blocking prediction](original/preempt) | Use cooperative cancellation for native plugins. Use a process when forced termination is required |
| [Fixed-entry resident demo](original/resident) | Use the [project-wide FTLC developer host](../project) and ordinary source files |

## Review historical results

The [original files](original) keep 99 retired sources, inputs, patches and measurements available for line-by-line review. The [support archive](support.tar.xz) holds the remaining 323 UTF-8 text files from the same point in time. Together they restore the historical `cpp/` independently of the current host. The archive contains no executables, engines or compilers. Experiments require their original external dependencies. Commands in historical reports apply to that snapshot.

From the repository root use Python 3.12 or later. Choose a new destination outside the active `cpp/`. The script checks LF content against the [file digests](original.sha256) before creating the destination tree.

```sh
python -B cpp/archive/restore.py target/retired
```

```text
verified 422 files
created historical source copy
```

Reusing the directory exits with `restore: choose a new path`. A destination in the active source tree produces `restore: select a destination outside cpp`. Restoration never runs the retired code.
