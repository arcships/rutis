# Rutis plugin development tools

[中文](packages.md)

The [Rust guide](rust.en.md) covers authoring, building, publishing and consuming both in-process `rust-native` and process-isolated `rust` packages. Consumers need no Rust tools. Rust, C++, Python, Node, Bun, Go and Swift share dependency resolution, locks, updates and deployment commands.

Extract the Windows SDK and open PowerShell there. The launcher uses Python 3.12+. Additional tools depend on the selected source and adapter. Save the SDK path before changing directories. For a checkout, build with `python -B cpp/build_ftlc.py --release` and use `cpp/rutis.ps1`. CMake installs the same launcher, or use `./rutis` on Unix. Set `RUTIS_HOST` to select the executable.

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

The first call in a fresh process returns `2`. Use `.\deployed\run.ps1` to keep it running. The archive includes sources, configuration, host, installed packages and the Rutis Python SDK when needed. Tests run on an extracted copy before replacing the output. Python plugins require Python 3.12+ on the target. Bundles built with `ftlc-native` include `bin/rutis-ftlc` and its license notices. Preserve executable permissions when extracting on Unix. The `ftlc-memory` SDK embeds its compiler. Only `platform-cxx` needs a target C++20 toolchain and applicable system libraries. Only run trusted projects. Keep secrets out of configuration as it ships with the application.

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

## Language packages

Use `new NAME --kind LANG` for an independent package or `plugin NAME --lang LANG` in an app. Choose a host with the corresponding adapter enabled. Prepare the matching runtime on the target machine.

| LANG | Author | Consumer |
| --- | --- | --- |
| cpp, py | C++ SDK or Python 3.12+ | FTLC or C++20 toolchain for source modules, Python for scripts |
| node, bun | JavaScript, Node with npm for runner setup | Matching engine and locked runner dependencies |
| go, swift | Build with Go or Swift and its SDK | Matching platform binary and any required shared libraries |
| rust, rust-native | Build with Cargo and the Rust SDK | Matching executable or trusted library, no Cargo |

From a fresh directory with the launcher and registry set as above, try

```powershell
& $r setup
& $r new market
& $r -C market plugin counter
& $r new goreader --kind go --uses counter
& $r -C goreader build goreader
& $r -C goreader publish
& $r -C market add 'goreader@^1.0.0'
& $r -C market install --frozen
& $r -C market invoke goreader.read
& $r -C market upgrade goreader
```

The first call prints `1`. Omit `setup` for this Go-only consumer. Use it for the JavaScript runtime cache. `build NAME --locked` reuses the language lock. Use `build NAME` to admit dependency changes before publishing. Editing Go or Swift invalidates the binary. Build again before publishing. The dev watcher rebuilds changed local programs. Consuming a binary package and editing a Python or C++ plugin need no Rust build. Set `RUTIS_GO_SDK` or `RUTIS_SWIFT_SDK` to use a different SDK source tree. See [the installed SDK test](tests/language_packages.py).

### Import an existing plugin

Use an exact source with `add` or `upgrade`. Examples of accepted syntax are `npm:NAME@1.0.0`, `pypi:NAME@1.0.0`, `go:DOMAIN/OWNER/APP@v1.0.0`, `../plugin.tgz`, a relative wheel path, a package directory or an SDK executable. These must supply a Rutis plugin. Python packages need a `rutis.plugins` entry point. To expose ordinary library functions through a dedicated adapter, see [embedded packages](embedded.en.md).

The first resolution needs npm, pip or Go as appropriate. npm scripts are disabled. Published Python dependencies require wheels. A local Python project can run its build backend in a temporary copy. Only use trusted inputs. Preserve the registry's `origins` directory for offline recovery. `install --frozen` checks the target, Python ABI when applicable, and snapshot digest. A missing or changed archive fails the install. `setup` prepares the Node runner separately. See [ecosystem](tests/ecosystem.py) and [Go module tests](tests/go_packages.py).

For an older app with `installed.from`, run `& $r -C old migrate ../converted`. Choose an absent directory outside the original. Exact versions can come from the source, package-lock.json or uv.lock. Use repeated `--pin SOURCE@VERSION` for missing versions. Conflicts are errors. Inspect rutis.migration.json and run `verify`, `check` and an application smoke test there before switching. Keep the untouched directory, old executable, dependencies and separate backups of application data. See [the cutover procedure](../docs/design-cpp-transition-2026-12-31.en.md).

## Packages, modules and versions

- Use `new name --kind cpp`, `--kind py` or `--kind headers` for standalone plugin or header packages. Names start with a lowercase letter and use lowercase letters, digits and underscores. C++ plugins have name/plugin.cpp and adjacent headers. Python plugins have name.py. Header packages export include. Write `#include <pkg/scale/step.hpp>` after installing scale. compile_flags.txt provides SDK and package paths to editors.
- rutis.package.json records metadata, local plugins and dependencies. rutis.json owns instance configuration, with rows wired on install. rutis.lock pins versions and SHA-256 digests. Commit these three files. Reserve .rutis for generated dependencies.
- `add ../audit` takes a local snapshot. Run update after editing its source. Distributed packages depend on registry versions. The directory registry defaults to .rutis/registry in the user home and accepts RUTIS_REGISTRY or --registry. Publish writes an immutable .rutispkg there. No network publication or install hooks.
- `add 'audit@~1.0.0'` supports stable three-part versions, exact pins, *, ~ and ^. Each package has one version satisfying all direct and transitive constraints. The resolver backtracks on conflict. Install prefers locked versions. Install --frozen rejects lock or configuration changes. Update resolves again. Restoring needs the directory registry or local source. List shows dependencies. Verify compares the installed files. Remove prunes unreachable packages.
- For a new release, change version in rutis.package.json and publish. The host watches installed modules and included headers. Candidate dependencies are checked before replacing project files. Runtime compile or configuration errors leave the prior generation running and keep author edits on disk. Avoid editing .rutis directly.

## Upgrade failure and recovery

Use matching SDK and host versions for `rutis update` and for `add` or `install` when replacing a locked dependency in an app. The upgrade **runs trusted plugin startup code** in a temporary project, including C++, Python and both Rust modes. The probe includes only deployable sources and dependencies. Resources available only in the original directory or a busy listening port can cause rejection. Rutis archives have no installation scripts. Consuming prebuilt Rust packages needs no Cargo.

- With no host running, the startup probe must succeed. All local `rutis-host run` and `dev` processes using the same `rutis.json` must also accept the upgrade, including development hosts with a local `rutis.dev.json` override. Calls may wait briefly during activation. Each host migrates its own state.
- A veto or a write failure before commit returns a nonzero exit code and restores bindings, transitive packages, configuration, manifest and lock without fetching old packages. The installer leaves user files and direct local source edits alone.
- If the installer exits, atomic replacement of `rutis.lock` decides recovery. Before replacement the old version wins. After replacement the new version wins. The next SDK command recovers before reading the project. For `Recovery pending`, release busy files and run `rutis verify`. Success prints `verified rutis.lock`. Keep `.rutis-upgrade`, backups, locks and `.rutis-stage-hosts` intact.
- This covers process interruption on one local filesystem. Older hosts, custom embeddings and other machines do not vote. Embedders can veto a candidate by throwing from the callback to `Host::load_transactional`. Restart preserves package versions. In-memory snapshots remain session-local. External writes by plugins, a host crash and power-loss corruption are outside the rollback guarantee.

## Host extensions

Install the CMake development library and use `find_package(rutis CONFIG REQUIRED)` with `rutis::host`. In `<rutis/extension.hpp>`, Extension groups version metadata, runtime adapters, native service plugins, event listeners and local services. Build with `HostBuilder{}.add(extension).build()`. Inject an executor with executor, and query enabled extensions with inspect. The builder rejects incompatible API majors, duplicate names and conflicting prefixes. This is a source interface. Use a consistent toolchain for all extensions and the host. See cpp/examples/extension in the repository.
