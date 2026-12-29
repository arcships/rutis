# Rutis plugin development tools

[中文](packages.md)

The [Rust guide](rust.en.md) covers authoring, building, publishing and consuming both in-process `rust-native` and process-isolated `rust` packages. Consumers need no Rust tools. Rust, C++ and Python share dependency resolution, locks, updates and deployment commands.

Extract the Windows SDK and open PowerShell there. Development commands use the Python 3.12+ standard library. Save the SDK path before changing directories. For a checkout, build with `python -B cpp/build_ftlc.py --release` and use `cpp/rutis.ps1`. CMake installs the same launcher, or use `./rutis` on Unix. Set `RUTIS_HOST` to select the executable.

## Create, develop and deploy an application

```powershell
$r = (Resolve-Path .\rutis.ps1).Path
$env:RUTIS_REGISTRY = Join-Path $PWD "registry"
& $r new shop
& $r -C shop plugin counter
& $r -C shop plugin welcome --lang py --uses counter
& $r new audit --kind cpp --listen counter.changed
& $r -C audit publish
& $r -C shop add 'audit@^1.0.0'
& $r -C shop check
& $r -C shop test
& $r -C shop invoke welcome.read
& $r -C shop dev --stdio
```

The invocation prints `1`. Development mode starts a fresh host. Send these two lines on standard input. Make code changes by saving source files.

```json
{"op":"call","target":"welcome.read"}
{"op":"call","target":"audit.value"}
```

Both return `rutis> {"ok":true,"value":1}`. In shop/counter/plugin.cpp change `+ delta` to `+ delta * 2`. Wait for reloaded, then repeat the calls to get 3 and 2. Use `{"op":"inspect"}` to see bindings and generations, and `{"op":"shutdown"}` to exit. A failed compile or migration leaves the previous generation running. For state busy, save again once pending work completes. Snapshots expire on process exit.

```powershell
& $r -C shop bundle
Expand-Archive shop/dist/shop-1.0.0.zip -DestinationPath deployed
.\deployed\run.ps1 invoke welcome.read '[]'
```

The first call in a fresh process returns `2`. Use `.\deployed\run.ps1` to keep it running. The archive includes sources, configuration, host, installed packages and the Rutis Python SDK when needed. Tests run on an extracted copy before replacing the output. Python plugins require Python 3.12+ on the target. FTLC includes the compiler. CMake builds require a C++20 toolchain and applicable system libraries on the target. Only run trusted projects. Keep secrets out of configuration as it ships with the application.

## SDK

```cpp
#include <rutis/module.hpp>
void plugin(rutis::Module& ctx) {
    if (ctx.handle("echo", "read")) {
        if (!ctx.arity(0, 1)) return;
        ctx.reply(ctx.arg_or(0, ctx.string("hello")));
    }
}
```

Declaration and invocation share the same entry. Keep `handle` and `listen` reachable during discovery. Returning early from defining would skip those routes. RUTIS_MODULE_API and ctx.api() expose source API major 1. Existing explicit declarations, configuration, migration and lifecycle methods remain available.

| Use | Methods |
| --- | --- |
| Services and dependencies | handle, require, optional, has, methods, call, reply, fail, failed |
| Arguments and values | argc, arity, arg, arg_or, args, null, boolean/truth, integer/number, real/decimal, string/text, type, present |
| Objects and arrays | object, put, get, get_or, contains, key, list, append, at, size, parse, dump |
| Lifecycle | defining, starting, stopping, version, previous_version, state, save, schema, config, id, log, cancelled |
| Events and timers | listen, emit, serial, bail, parallel, waterfall, next, timeout, interval, timer |

Handles, strings and next are borrowed for one callback. Call next once at most inside a waterfall listener. Return after fail. Failed callbacks do not commit save. The host manages injection, events, timers and cleanup. FTLC supports ordinary control flow, calls, strings and numeric literals. Arbitrary global data, external libraries, exceptions and full STL are outside its current module subset.

Each tests/*.json file gets a fresh host. Cases in one file share state and run in sequence. Assert a return value or an error substring. After the edit above, add shop/tests/flow.json and run test again.

```json
[
  {"call":"welcome.read","expect":2},
  {"call":"audit.value","expect":1},
  {"call":"counter.next","args":[1,2],"error":"wrong number of arguments"}
]
```

## Packages, modules and versions

- Use `new name --kind cpp`, `--kind py` or `--kind headers` for standalone plugin or header packages. Names start with a lowercase letter and use lowercase letters, digits and underscores. C++ plugins have name/plugin.cpp and adjacent headers. Python plugins have name.py. Header packages export include. Write `#include <pkg/scale/step.hpp>` after installing scale. compile_flags.txt provides SDK and package paths to editors.
- rutis.package.json records metadata, local plugins and dependencies. rutis.json owns instance configuration, with rows wired on install. rutis.lock pins versions and SHA-256 digests. Commit these three files. Reserve .rutis for generated dependencies.
- `add ../audit` takes a local snapshot. Run update after editing its source. Distributed packages depend on registry versions. The directory registry defaults to .rutis/registry in the user home and accepts RUTIS_REGISTRY or --registry. Publish writes an immutable .rutispkg there. No network publication or install hooks.
- `add 'audit@~1.0.0'` supports stable three-part versions, exact pins, *, ~ and ^. Each package has one version satisfying all direct and transitive constraints. The resolver backtracks on conflict. Install prefers locked versions. Install --frozen rejects lock or configuration changes. Update resolves again. Restoring needs the directory registry or local source. List shows dependencies. Verify compares the installed files. Remove prunes unreachable packages.
- For a new release, change version in rutis.package.json and publish. The host watches installed modules and included headers. Candidate dependencies are checked before replacing project files. Runtime compile or configuration errors leave the prior generation running and keep author edits on disk. Avoid editing .rutis directly.

## Upgrade failure and recovery

Use matching SDK and host versions for `rutis update` and for `add` or `install` when replacing a locked dependency in an app. The upgrade **runs trusted plugin startup code** in a temporary project, including C++, Python and both Rust modes. The probe includes only deployable sources and dependencies. Resources available only in the original directory or a busy listening port can cause rejection. The installer runs no package installation scripts. Consuming prebuilt Rust packages needs no Cargo.

- With no host running, the startup probe must succeed. All local `rutis-host run` and `dev` processes using the same `rutis.json` must also accept the upgrade, including development hosts with a local `rutis.dev.json` override. Calls may wait briefly during activation. Each host migrates its own state.
- A veto or a write failure before commit returns a nonzero exit code and restores bindings, transitive packages, configuration, manifest and lock without fetching old packages. The installer leaves user files and direct local source edits alone.
- If the installer exits, atomic replacement of `rutis.lock` decides recovery. Before replacement the old version wins. After replacement the new version wins. The next SDK command recovers before reading the project. For `Recovery pending`, release busy files and run `rutis verify`. Success prints `verified rutis.lock`. Keep `.rutis-upgrade`, backups, locks and `.rutis-stage-hosts` intact.
- This covers process interruption on one local filesystem. Older hosts, custom embeddings and other machines do not vote. Embedders can veto a candidate by throwing from the callback to `Host::load_transactional`. Restart preserves package versions. In-memory snapshots remain session-local. External writes by plugins, a host crash and power-loss corruption are outside the rollback guarantee.

## Host extensions

Install the CMake development library and use `find_package(rutis CONFIG REQUIRED)` with `rutis::rutis`. In `<rutis/extension.hpp>`, Extension groups version metadata, runtime adapters, native service plugins, event listeners and local services. Build with `HostBuilder{}.add(extension).build()`. Inject an executor with executor, and query enabled extensions with inspect. The builder rejects incompatible API majors, duplicate names and conflicting prefixes. This is a source interface. Use a consistent toolchain for all extensions and the host. See cpp/examples/extension in the repository.
