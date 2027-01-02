# Rutis C++ source plugins

For new projects see [development commands, SDK, dependencies and deployment](packages.en.md).

See [Rust development and deployment](rust.en.md) to consume Rust binaries or publish a plugin with Cargo.

The Windows x64 development archive includes the host with embedded FTLC, OpenSSL, a C++ module header and the Python SDK. Source plugins compile inside the host without a separate ftlc.exe. The example needs Python 3.12 or later on PATH. Only open trusted projects. Even check compiles and runs declarations. Native code has access to the host process.

## What developers see

**Running the example** Open PowerShell in the extracted archive. The first command prints `1`. The second starts a live development session.

```powershell
.\run.ps1 invoke welcome.read '[]' example/rutis.json
.\run.ps1 dev example --stdio
```

From the repository run `python -B cpp/build_ftlc.py --release --test`. Set `$env:RUTIS_PYTHON_PATH="$PWD/python/rutis"`. Replace `.\run.ps1` with `.\target\ftlc\release\rutis-host.exe` and `example` with `cpp/examples/modules`. Run `python -B cpp/package_ftlc.py` to create a local archive. Packaging extracts it into a new directory and calls the example.

**Plugin authors** Implement `void plugin(rutis::Module& ctx)` per module as in counter/plugin.cpp and audit/plugin.cpp. By default `cpp:counter` resolves counter/plugin.cpp or counter.cpp. Set the root with `runtimes.cpp.project`. Quoted project headers trigger dependent reloads on save. Use include guards and avoid cyclic includes.

1. In `defining()` declare a version, configuration schema, required or optional services, methods, events and timers. Each active instance owns its state.
2. In `starting()` initialize or migrate via `previous_version()`, `state()` and `save()`. Fresh instances have previous version 0. Snapshots must be serializable. Only a successful callback commits changes to its generation.
3. Use `method()`, `event()` and `timer()` to handle work. Use `call()`, `emit()`, `arg()` and `reply()`. Handles and string pointers are borrowed for one invocation. Return immediately after `fail()`.
4. Use `stopping()` for cleanup. The host removes services and listeners, cancels timers and releases old images. State transfers during transactional replacement of the same module and instance. It does not survive process restart. On `counter: state busy, retry reload` let the outstanding call finish and save again.

**Host users** Enter the following requests one per line. The first prints `rutis> {"ok":true,"value":1}`. The graph in the second response includes actual bindings, generations, files, backends, call counts, outstanding calls and resource counts. State contents stay private.

```json
{"op":"call","target":"welcome.read"}
{"op":"inspect"}
```

In another terminal run `Copy-Item example/updates/counter-v2.cpp example/counter/plugin.cpp`. After reload send `{"op":"call","target":"counter.details"}` and see `rutis> {"ok":true,"value":{"count":1,"label":"requests"}}`. Copying the original back rejects the downgrade. Restore version 2 to continue. Exit with `{"op":"shutdown"}`.

For slow calls send `{"op":"start","target":"welcome.read"}` followed by `{"op":"result","ticket":"1"}` using the returned ticket. Tickets belong to the session and a completed result can be consumed once. Embedders use `Host::call_async`, `Host::poll` and `Host::inspect`. A custom Executor must enqueue each accepted job for asynchronous execution exactly once. Runtime adapters can return a RuntimePlan with instantiate or with process commands. Nodes reuse the same adapters.

## Limits

To retain cycles and shared references, declare node fields with `ctx.graph_field` during definition. The host migrates the saved graph by ID before starting the candidate. See [examples, diagnostics and proof boundaries](verification/README.en.md).

FTLC compiles modules to native code in memory. Use the SDK, ordinary control flow, local values, direct calls and literals. The in-memory linker cannot handle arbitrary CRT calls, foreign libraries, global data, exceptions or the full STL. The `ftlc-native` candidate launches the packaged FTLC 0.6.2 compiler for each unit and loads the resulting module without a plugin DLL. The compiler uses temporary files. Only `platform-cxx` uses `RUTIS_CXX` and temporary shared libraries. For both external compilers, `RUTIS_COMPILER_TIMEOUT_MS` is an integer from 1 to 3600000, default 60000. An invalid setting fails compilation with `invalid RUTIS_COMPILER_TIMEOUT_MS`. A timeout stops the compiler process group or job. Load only trusted sources. These limits cannot interrupt arbitrary code inside the host. All builds use the same plugin entry. Module replacement rebuilds affected instances. Arbitrary object memory, native pointers, file and network effects cannot roll back. Compilation and commit occupy the owner loop. Outstanding asynchronous requests can survive to later turns. Updates do not guarantee uninterrupted response.
