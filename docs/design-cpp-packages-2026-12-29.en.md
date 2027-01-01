# C++ plugin development and delivery

[中文](design-cpp-packages-2026-12-29.md)

> Historical baseline. See the [current scope and acceptance tests](design-cpp-transition-2026-12-31.en.md) before using these results.

Experimental implementation · [#1524](https://github.com/arcships/rutis/issues/1524)

## Problem and decisions

Authors had to copy examples, wire rows, distribute headers and write deployment scripts. Development tools use the Python 3.12 standard library to keep archive and version handling outside the C++ host event loop. A directory registry supports offline use. Only run trusted source. Installation runs no package scripts.

## What developers see

- Authors run `rutis new shop` and see `created shop (app)`. Inside that directory, `rutis plugin counter` prints `created cpp:counter` and writes `counter/plugin.cpp`. A duplicate prints `rutis: name already in use: counter`. Choose another name. Running `rutis invoke counter.next` prints `1`.
- Assemblers run `rutis add scale@^1.0.0`. Missing versions produce `rutis: no compatible package: scale (^1.0.0)`. Publish into the configured registry and retry. For `rutis: stale rutis.lock, run install`, refresh the lock. Use `#include <pkg/scale/step.hpp>` after installation.
- Embedders compose extensions with `rutis::HostBuilder` and query `Host::inspect()`. A major mismatch throws `unsupported extension API: tools`. Rebuild against current headers.
- Deployers run `rutis bundle` to produce `dist/shop-1.0.0.zip`. Extract and run the host from bin. For `rutis: installed files changed, run install`, restore from the lock.

- A deployer runs `rutis update` with `textkit@1.0.0` installed. In the Rust process fixture, startup rejection exits with code 1 and prints the following line.

```text
rutis: upgrade rejected (textkit@1.0.0 -> textkit@1.1.0): cold startup failed: rutis-host: textkit: RustPluginError: unexpected optional service. Previous version retained. Run rutis verify
```

  The existing instance keeps serving. Running `rutis verify` prints `verified rutis.lock`. The previous release can restart without the registry. A competing writer gets `rutis: project edit in progress, retry after it finishes`.

## Commit point for application dependency upgrades

The [installer](../cpp/tools/rutis_dev/upgrade.py) serializes edits with an OS file lock. Each [CLI host](../cpp/src/upgrade.hpp) using the local project holds a separate lease that the OS releases on exit. For a locked dependency replacement, the installer first starts trusted plugins in a disposable project copy. Once all participants pause, the installer saves the previous package tree and changed configuration and manifest in `.rutis-upgrade/old`, then puts the candidate in place. Hosts vote inside Core's reversible commit callback. Busy state transfers retry while writes finish. Any veto or timeout aborts the upgrade. With no participants only the cold start is required.

The installer atomically replaces the root lock with `.rutis-upgrade/new/rutis.lock` last. If the staged lock remains, restore the old version. Otherwise finish the new one. Surviving participants and subsequent commands follow the same recovery order after installer death. Only collect backups once all live hosts acknowledge the decision. Sharing violations leave the journal intact. Release the file and run `rutis verify`. See the [user guide](../cpp/packages.en.md#upgrade-failure-and-recovery) for scope and limits on external side effects.

## Rules and compatibility

rutis.package.json lists name, version, kind, local plugins and dependencies. rutis.json owns instance configuration. Resolve one stable three-part version per package, combining direct and transitive constraints. Reject cycles, changed contents and incompatible SDKs. Ship allowlisted sources and preserve existing row configuration. Old projects and protocol 5 stay compatible. The C++ host continues to compile source as a departure from the multi-language plan. Extensions compose at host construction and reuse Core.

## Implementation and acceptance

Create a fresh project, publish, install, call across languages, upgrade, roll back errors, edit live source and deploy without the original tree. Exercise extension composition, rejection and cleanup with an independent C++ test.
