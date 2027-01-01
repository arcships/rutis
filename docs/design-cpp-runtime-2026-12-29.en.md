# C++ source plugins in the shared host

[中文](design-cpp-runtime-2026-12-29.md)

> Historical baseline. See the [current scope and acceptance tests](design-cpp-transition-2026-12-31.en.md) before using these results.

Experimental implementation · [#1522](https://github.com/arcships/rutis/issues/1522)

## Problem

Embedding applications had to relink to add a native plugin. Previously check printed `rutis-host: unknown runtime: cpp`.

## What developers see

**Plugin authors** implement `void plugin(rutis::Module& ctx)` as in the [example](../cpp/examples/modules/counter/plugin.cpp). Declaration, startup, call, event and stop phases use instance state. See the [project configuration](../cpp/examples/modules/rutis.json).

**Assemblers** run `rutis-host invoke welcome.read "[]" cpp/examples/modules/rutis.json` from the repository root and see `1`. Removing the counter directory gives `rutis-host: missing C++ module: counter`. Restore it to continue. A migration reporting `migration rejected` gives `rutis-host: reload rejected: counter: migration rejected; nothing changed` in dev. Correct it and save again.

**Host owners** call `Host::load` and drive `poll`. Use `call_async` and wait for completion. Early reads throw `call pending`. Deployers must trust all source code. Native plugins have host memory access.

## Decisions and rules

`cpp:name` resolves name/plugin.cpp or name.cpp under the configured project. Explicit method shapes and schemas avoid compiler reflection. FTLC on Windows x64 compiles a restricted C++ module in memory. CMake uses the platform toolchain. Pin code by module version and keep state per instance generation. Discard failed candidates without replaying outstanding calls. Migrate value snapshots because native pointers cannot survive replacement. File and network effects cannot be rolled back. Core owns gating and cleanup order.

## Compatibility and departures from the master plan

The C++ host compiles trusted projects as requested. In-process modules use the native queue, serialize within a generation, advertise no remote reentrancy and need no protocol endpoint. Existing processes and nodes retain protocol 5. Older hosts reject the cpp prefix. Use node service sharing for deployed services. Ship the SDK with the host.

## Implementation and acceptance

P0 resolves modules in the registry and reuses Core. Separate execution, link, event and configuration state. P1 exercises file changes, migration, rollback, live services, diagnostics and installation with two C++ modules and one Python module.

See the [guide](../cpp/modules.en.md) and [acceptance script](../cpp/tests/modules.py). On Windows x64 the standard FTLC and CMake hosts passed 16 test groups each. The FTLC fiber host passed the same module scenario with one worker and zero spares. A header edit preserved the audit generation. Failed compilation, migration, Python imports and configuration preserved old generations. Migration converted the integer 7 to a record with count and label. Further checks covered a pending Python call across an audit replacement, two independent instances, and hosting and withdrawing a cpp service over loopback.

Embedders return a NativeModule from RuntimePlan.instantiate. Process plans still supply commands. Nodes use the configured adapters on the receiving side. SessionStore owns sessions and references, EventBus owns subscriptions, NodeDirectory owns connections and ProjectState holds active and candidate plans. Host coordinates commit. Asynchronous calls return control after submission. The event loop handles replies and future resolution. Only use this path for trusted code. Platforms outside Windows have not been verified locally.
