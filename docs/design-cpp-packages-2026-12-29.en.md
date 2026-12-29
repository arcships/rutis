# C++ plugin development and delivery

[中文](design-cpp-packages-2026-12-29.md)

Experimental implementation · [#1524](https://github.com/arcships/rutis/issues/1524)

## Problem and decisions

Authors had to copy examples, wire rows, distribute headers and write deployment scripts. Development tools use the Python 3.12 standard library to keep archive and version handling outside the C++ host event loop. A directory registry supports offline use. Only run trusted source. Installation runs no package scripts.

## What developers see

- Authors run `rutis new shop` and see `created shop (app)`. Inside that directory, `rutis plugin counter` prints `created cpp:counter` and writes `counter/plugin.cpp`. A duplicate prints `rutis: name already in use: counter`. Choose another name. Running `rutis invoke counter.next` prints `1`.
- Assemblers run `rutis add scale@^1.0.0`. Missing versions produce `rutis: no compatible package: scale (^1.0.0)`. Publish into the configured registry and retry. For `rutis: stale rutis.lock, run install`, refresh the lock. Use `#include <pkg/scale/step.hpp>` after installation.
- Embedders compose extensions with `rutis::HostBuilder` and query `Host::inspect()`. A major mismatch throws `unsupported extension API: tools`. Rebuild against current headers.
- Deployers run `rutis bundle` to produce `dist/shop-1.0.0.zip`. Extract and run the host from bin. For `rutis: installed files changed, run install`, restore from the lock.

## Rules and compatibility

rutis.package.json lists name, version, kind, local plugins and dependencies. rutis.json owns instance configuration. Resolve one stable three-part version per package, combining direct and transitive constraints. Reject cycles, changed contents and incompatible SDKs. Ship allowlisted sources and preserve existing row configuration. Old projects and protocol 5 stay compatible. The C++ host continues to compile source as a departure from the multi-language plan. Extensions compose at host construction and reuse Core.

## Implementation and acceptance

Create a fresh project, publish, install, call across languages, upgrade, roll back errors, edit live source and deploy without the original tree. Exercise extension composition, rejection and cleanup with an independent C++ test.
