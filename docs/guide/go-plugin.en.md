# Write a Go Plugin

From a new project to a release: a plugin `greeter` that provides the service `greeter` and uses a service `translate` that someone else provides. Needs Go 1.24 or later.

The `rutis-host` commands below (create the project, run it in a local host, call a service) run as `npx @arcships/rutis-host …`, which needs Node; or install it first, see [rutis-host: Installation](rutis-host.en.md#installation), and write `rutis-host …`. The tests (`go test`) need it installed: `rutis-host` on `PATH`, or its path in `RUTIS_HOST`; the first block installs it with npm.

## 1. Start a project

<!-- example: go-en run -->
```bash
npm install --global @arcships/rutis-host
npx @arcships/rutis-host new greeter --lang go
cd greeter
go mod tidy
go test ./...
```

A Go plugin is compiled into a binary (`cmd/greeter`), which the host runs.

The project:

| File | What it is |
| --- | --- |
| `plugin.go` | The plugin (package `greeter`, exports `Plugin`) |
| `plugin_test.go` | Its test (`go test` needs `rutis-host`) |
| `cmd/greeter/main.go` | The binary: `rutis.Serve(greeter.Plugin)` |
| `rutis.dev.json` | The rows when you run it locally (step 7) |
| `go.mod` | The module path (change it to yours); depends on `github.com/arcships/rutis/go/rutis` |
| `.github/workflows/release.yml` | On a `v*` tag, tests and publishes the binaries for each platform to a GitHub Release (step 8) |

## 2. Provide a service

The generated `plugin.go`:

<!-- example: go-en file=greeter/plugin.go -->
```go
// Package greeter is a rutis plugin. The Go plugin guide
// (docs/guide/go-plugin.en.md) takes it on from here: step 2 explains this
// file, step 3 adds a service it uses.
package greeter

import (
	"github.com/arcships/rutis/go/rutis"
)

// Config is the plugin's configuration; its JSON Schema is derived from it
// (step 4 of the guide).
type Config struct {
	Greeting string `json:"greeting,omitempty" doc:"how to greet"`
}

// Greeter is the service the plugin provides: its exported methods are the
// service's methods (Hello is `hello` to other languages).
type Greeter struct {
	greeting string
}

func (g *Greeter) Hello(name string) string { return g.greeting + ", " + name + "!" }

var Plugin = rutis.Define(rutis.Plugin[Config]{
	Name: "greeter",
	// Services this plugin uses: Inject: []string{"translate"}, then
	// ctx.Use("translate", &translate) (step 3 of the guide).
	Inject: []string{},
	// The services it provides, and their methods.
	Provides: rutis.Provides{"greeter": rutis.MethodsOf[*Greeter]()},
	Apply: func(ctx *rutis.Ctx, config Config) error {
		greeting := config.Greeting
		if greeting == "" {
			greeting = "Hello" // a field the row leaves out is the zero value
		}
		ctx.Provide("greeter", &Greeter{greeting: greeting})
		return nil
	},
})
```

- `rutis.Define` defines the plugin; `Apply` runs when the plugin starts.
- `ctx.Provide("greeter", …)` provides the service `greeter`: the value's exported methods are the service's methods, written with a lower-case first letter in other languages (`Hello` is `hello`).
- `Provides` comes with the template: each service's name and the type providing it; add an entry like it for each service you add (what it is for: [Go's rules](#gos-rules)).

## 3. Use a service

`greeter` translates its greeting with the `translate` service. Replace `plugin.go` with:

<!-- example: go-en file=greeter/plugin.go -->
```go
package greeter

import (
	"context"

	"github.com/arcships/rutis/go/rutis"
)

type Config struct {
	Greeting string `json:"greeting,omitempty" doc:"how to greet"`
}

// The service it uses: one function field per method (Text is text).
type Translate struct {
	Text func(ctx context.Context, text string) (string, error)
}

type Greeter struct {
	translate Translate
	greeting  string
}

func (g *Greeter) Hello(ctx context.Context, name string) (string, error) {
	word, err := g.translate.Text(ctx, g.greeting) // pass ctx on
	if err != nil {
		return "", err
	}
	return word + ", " + name + "!", nil
}

var Plugin = rutis.Define(rutis.Plugin[Config]{
	Name:     "greeter",
	Inject:   []string{"translate"},
	Provides: rutis.Provides{"greeter": rutis.MethodsOf[*Greeter]()},
	Apply: func(ctx *rutis.Ctx, config Config) error {
		var translate Translate
		if err := ctx.Use("translate", &translate); err != nil {
			return err
		}
		greeting := config.Greeting
		if greeting == "" {
			greeting = "Hello"
		}
		ctx.Provide("greeter", &Greeter{translate: translate, greeting: greeting})
		return nil
	},
})
```

- `Inject` lists the services it uses. The plugin starts once they are all ready, and stops when one of them goes away.
- A service the plugin can do without goes in `Optional: []string{"llm"}` instead of `Inject`: rutis does not wait for it; `ok, err := ctx.Get("llm", &llm)` binds it as `Use` does, `false, nil` when it was not there as the plugin started (see [plugin API: optional services](plugin-api.en.md#optional-services); rutis-host 0.20 or later).
- `ctx.Use("translate", &translate)` fills a struct of function fields with the service: the field names are the method names, and with a lower-case first letter they are the names on the wire. When the provider is in this process, other targets work too: an interface the provider's object implements gets the object itself, with plain Go calls (a method may take a function or return two values); an `any` target gets it too; a field whose type is exactly the provider's method takes that method, with no error needed last. For a provider in another process, an `any` target gets a `*advanced.Service` (a proxy whose calls cross processes); a non-empty interface fails (`use <name>: <interface> is an interface, which only a service provided in this process fills: for one of another process, use a struct of function fields or *advanced.Service`), so write a struct of function fields or take a `*advanced.Service` (`var svc advanced.Service`, then `ctx.Use(name, &svc)`; `Local()` says whether the provider is in this process).
- Pass the `ctx` a method receives on when you call another service; do not replace it with `context.Background()` (why: "The call chain" in [Go's rules](#gos-rules)).

The template's test fails now (it gives no `translate`); step 6 replaces it.

## 4. Configuration

`Config` is the configuration: its JSON Schema is derived from the type, field names from the `json` tags, descriptions from the `doc` tags.

- A field the row leaves out is the zero value, so defaults are given in `Apply`: above, an empty `greeting` is `Hello`.
- Before `Apply`, the configuration is validated against the Schema: a row whose configuration does not match fails with `config: …`, and `Apply` is not called.
- Where it comes from: in a test, the third argument of `rutistest.Load` (step 6); at run time, the `config` of the plugin's row in the host (`rutis.dev.json` in step 7).

A hand-written Schema, defaults with `default`, telling "left out" from "written empty": see [plugin API: Configuration](plugin-api.en.md#configuration).

A Go `json` tag sets the property name. Omitting `omitempty` does not make it required. To require a field or publish a default, set `Plugin.Schema` with JSON Schema’s `required` or `default`. A fallback in `Apply` only takes effect when the plugin starts.

## 5. Emit and listen to events

Each greeting, `greeter` emits the event `greeter/greeted` with the name; it also listens to that event itself to count the greetings, which a new method `count` returns. Replace `plugin.go` with:

<!-- example: go-en file=greeter/plugin.go -->
```go
package greeter

import (
	"context"
	"sync/atomic"

	"github.com/arcships/rutis/go/rutis"
)

type Config struct {
	Greeting string `json:"greeting,omitempty" doc:"how to greet"`
}

// The service it uses: one function field per method (Text is text).
type Translate struct {
	Text func(ctx context.Context, text string) (string, error)
}

type Greeter struct {
	plugin    *rutis.Ctx
	translate Translate
	greeting  string
	greeted   atomic.Int64
}

func (g *Greeter) Hello(ctx context.Context, name string) (string, error) {
	word, err := g.translate.Text(ctx, g.greeting) // pass ctx on
	if err != nil {
		return "", err
	}
	if err := g.plugin.Parallel(ctx, "greeter/greeted", name); err != nil {
		return "", err
	}
	return word + ", " + name + "!", nil
}

func (g *Greeter) Count() int64 { return g.greeted.Load() }

var Plugin = rutis.Define(rutis.Plugin[Config]{
	Name:     "greeter",
	Inject:   []string{"translate"},
	Provides: rutis.Provides{"greeter": rutis.MethodsOf[*Greeter]()},
	Apply: func(ctx *rutis.Ctx, config Config) error {
		var translate Translate
		if err := ctx.Use("translate", &translate); err != nil {
			return err
		}
		greeting := config.Greeting
		if greeting == "" {
			greeting = "Hello"
		}
		greeter := &Greeter{plugin: ctx, translate: translate, greeting: greeting}
		ctx.On("greeter/greeted", func(context.Context, ...any) (any, error) {
			greeter.greeted.Add(1)
			return nil, nil
		})
		ctx.Provide("greeter", greeter)
		return nil
	},
})
```

- `ctx.Parallel(ctx, name, args...)` waits for all listeners before `Hello` returns. The test can then read the count.
- `ctx.Emit(ctx, name, args...)` emits an event and returns at once, without waiting for the listeners; the `error` only says the event was refused. The first argument is the `ctx` the caller gave.
- `ctx.On(name, listener)` listens to an event. All the listeners in a host, in every language and process, are on one event bus: other plugins, in other languages too, receive `greeter/greeted` as well. Listeners go away when the plugin unloads.

The other ways to emit (waiting for the listeners' results, and so on): see [plugin API: Events](plugin-api.en.md#events).

## 6. Test

Replace `plugin_test.go` with:

<!-- example: go-en file=greeter/plugin_test.go -->
```go
package greeter

import (
	"context"
	"testing"

	"github.com/arcships/rutis/go/rutis/rutistest"
)

// The fake translate: a Go value whose exported methods are the service's.
type fakeTranslate struct{}

func (fakeTranslate) Text(text string) string {
	words := map[string]string{"Hello": "Bonjour", "Hi": "Salut"}
	if word, ok := words[text]; ok {
		return word
	}
	return text
}

func TestHello(t *testing.T) {
	loaded := rutistest.Load(t, Plugin, Config{Greeting: "Hi"}, map[string]any{"translate": fakeTranslate{}})
	greeted := make(chan []any, 1)
	loaded.On("greeter/greeted", func(_ context.Context, args ...any) (any, error) {
		greeted <- args
		return nil, nil
	})

	greeter := loaded.Service("greeter")
	var text string
	if err := greeter.Call(context.Background(), "hello", &text, "Ada"); err != nil {
		t.Fatal(err)
	}
	if text != "Salut, Ada!" {
		t.Fatalf("hello: got %q", text)
	}
	if args := <-greeted; len(args) != 1 || args[0] != "Ada" {
		t.Fatalf("greeter/greeted: got %v", args)
	}
	var count int64
	if err := greeter.Call(context.Background(), "count", &count); err != nil {
		t.Fatal(err)
	}
	if count != 1 {
		t.Fatalf("count: got %d", count)
	}
	loaded.Unload()
}
```

<!-- example: go-en run -->
```bash
go test ./...
```

- `go test` needs `rutis-host`: on `PATH`, or the path in `RUTIS_HOST`. The test process runs the Go runtime and starts `rutis-host test` once; each `Load` is a row of that host.
- `rutistest.Load(t, plugin, config, services)` loads the plugin as a row, in its real runtime under the real rutis kernel. The last argument gives the services the plugin uses, here a fake `translate`: a plugin of the test's provides them.
- `loaded.Service("greeter")` gets a service the plugin provides; `Call(ctx, method, &result, args...)` calls it.
- `loaded.On` listens to the plugin's events; the listener is a plugin of the test's, on the host's bus.
- While the plugin is not up, `loaded.Service(name)` fails the test with the row's state line, exactly as `dev` says it (`rutistest: greeter: waiting for translate (nothing provides it yet)`); `loaded.Waiting()` gives that line, and `""` once it runs. A call that does not return is failed by the tool at 30 seconds (or at the `ctx`'s own deadline), as a `*rutistest.Error` whose `Code` is `timeout`.
- `loaded.Unload()` unloads the plugin; the row also goes when the test ends.
- The host checks the row’s config against the plugin schema and waits for the services listed in `Inject`. Here that service is `translate`.

The service types a host gives (`rutis-host types`) come in TypeScript and Python only; a Go plugin writes the struct of function fields from the methods in the host's documentation. The rest of the testing tool: see [plugin API: The Go test tool](plugin-api.en.md#the-go-test-tool).

## 7. Run it locally and try it

`rutis-host dev` runs the project in a local host. Each plugin in a host is a **row**: `rutis.dev.json` lists the rows. `greeter` uses `translate`, so there are two:

<!-- example: go-en file=greeter/rutis.dev.json -->
```json
{
  "format": 1,
  "runtimes": { "py": { "project": "dev" } },
  "rows": [
    { "id": "greeter", "config": { "greeting": "Hello" } },
    { "id": "translate", "name": "py:fake_translate" }
  ]
}
```

- The row with the plugin's id (`greeter`) is the plugin itself, with no `name`; `config` is its configuration (step 4).
- The other row is a fake `translate`: `name` says which plugin the row runs, and `py:fake_translate` is the module `fake_translate` in the Python runtime. `runtimes.py.project` says the Python project is `dev/`.

Write fakes in another language `dev` runs (Python, TypeScript, Bun). Here it is Python, in the project's `dev/`:

<!-- example: go-en file=greeter/dev/fake_translate.py -->
```python
from rutis import define_plugin

WORDS = {"Hello": "Bonjour", "Hi": "Salut"}


class FakeTranslate:
    async def text(self, text):
        return WORDS.get(text, text)


def apply(ctx, config):
    ctx.provide("translate", FakeTranslate())


plugin = define_plugin(apply, provides={"translate": FakeTranslate})
```

The Python runtime finds its interpreter in `dev/.venv`, which needs `rutis` installed (with [uv](https://docs.astral.sh/uv/)). There is no Go code in `dev/`, so `go build ./...` is not affected:

<!-- example: go-en run -->
```bash
uv venv dev/.venv
uv pip install --python dev/.venv/bin/python rutis
```

In TypeScript instead: `"runtimes": { "node": { "project": "dev" } }`, `npm install @arcships/rutis` in `dev/`, and the row's `name` is `./dev/fake-translate.ts`. In Go: see [A fake in Go](#a-fake-in-go) at the end of this step.

Run it:

<!-- example: go-en run until="greeter: running" -->
```bash
npx @arcships/rutis-host dev
```

```text
greeter: building
greeter: built in 0.3s
rutis-host dev: running greeter; changes reload it (Ctrl-C ends)
```

`dev` builds `cmd/greeter` and runs it as the runtime `go-greeter`: a binary is one runtime process in the host, and the Python fake is in another runtime, `py`. Then each row prints `greeter: running`, `translate: running` as it comes up (in either order); `rutis-host dev: services:` gives the services there are now and the row providing each (`rutis/loader` and `rutis/sessions` are the host's own services, written `host`: a plugin adds and removes rows while the host runs with `rutis/loader`, and hands the host a connection it made with `rutis/sessions`; this plugin does not need them, see [rutis-host: Managing plugins with rutis/loader](rutis-host.en.md#managing-plugins-with-rutisloader)); it is printed once every row is running, waiting or failed, and again whenever the services change, before or after the rows' state lines:

```text
rutis-host dev: services: greeter (greeter), rutis/loader (host), rutis/sessions (host), translate (translate)
```

In another terminal, in the project directory, see the host's state:

```console
$ npx @arcships/rutis-host status
rows:
  greeter: running
  translate: running
services:
  greeter: greeter
  rutis/loader: host
  rutis/sessions: host
  translate: translate
runtimes:
  go-greeter: running (pid 63269)
  py: running (pid 63219)
calls:
  none
```

Call the service once: each argument is a JSON value (strings in quotes), and the result prints as JSON; an error goes to standard error with exit status 1 ([rutis-host: Calling a service](rutis-host.en.md#calling-a-service)):

```console
$ npx @arcships/rutis-host call greeter.hello '"Ada"'
"Bonjour, Ada!"
$ npx @arcships/rutis-host call greeter.count
1
```

Change the code: in `plugin.go`, change `"!"` to `"!!"` and save. `dev` rebuilds and restarts only the runtime `go-greeter`; when the build fails, the old one keeps running:

```text
greeter: building
greeter: built in 0.3s
go-greeter: rebuilt and restarted
rutis-host dev: services: rutis/loader (host), rutis/sessions (host), translate (translate)
rutis-host dev: services: greeter (greeter), rutis/loader (host), rutis/sessions (host), translate (translate)
```

(While it restarts, `greeter` is missing from the services.)

```console
$ npx @arcships/rutis-host call greeter.hello '"Ada"'
"Bonjour, Ada!!"
```

A change to `dev/fake_translate.py` reloads only the row `translate`, without a rebuild; a change to `rutis.dev.json` takes effect while it runs too. What `fmt.Println` and `log` print shows in `dev`'s output. The other rules: see [rutis-host: Developing a plugin with dev](rutis-host.en.md#developing-a-plugin-with-dev).

### A fake in Go

A fake can be written in Go too, but not in `cmd/greeter`: that binary is the plugin you publish, and a host that `add`s it would get the fake as a row too. Write the fake as a binary of its own in `dev/`, run it yourself in another terminal, and have `dev` connect to it with a [connection row](rutis-host.en.md#remote-runtimes-and-devices):

```go
// dev/fake-translate/main.go: a fake translate for dev only, a binary of its own.
package main

import "github.com/arcships/rutis/go/rutis"

type FakeTranslate struct{}

func (FakeTranslate) Text(text string) string {
	words := map[string]string{"Hello": "Bonjour", "Hi": "Salut"}
	if word, ok := words[text]; ok {
		return word
	}
	return text
}

var plugin = rutis.Define(rutis.Plugin[struct{}]{
	Name:     "fake-translate",
	Provides: rutis.Provides{"translate": rutis.MethodsOf[FakeTranslate]()},
	Apply: func(ctx *rutis.Ctx, _ struct{}) error {
		ctx.Provide("translate", FakeTranslate{})
		return nil
	},
})

func main() { rutis.Serve(plugin) }
```

`rutis.dev.json` becomes:

```json
{
  "format": 1,
  "rows": [
    { "id": "greeter", "config": { "greeting": "Hello" } },
    { "id": "fakes", "name": "rutis-host/dial", "config": { "address": "ws://127.0.0.1:7601" } },
    { "id": "translate", "name": "fakes:fake-translate" }
  ]
}
```

First run the fake in one terminal. It waits on `127.0.0.1:7601` for the host to connect, and takes only connections presenting `RUTIS_TOKEN`:

```console
$ RUTIS_TOKEN=dev-only go run ./dev/fake-translate listen:ws://127.0.0.1:7601 --id fakes .
rutis: listening on ws://127.0.0.1:7601/
```

Then run `dev` in another terminal, with the same token (`RUTIS_TOKEN_<connection row id>`):

```bash
RUTIS_TOKEN_FAKES=dev-only npx @arcships/rutis-host dev
```

Besides the lines above, it prints that the row `fakes` connected:

```text
fakes: running
fakes: connected
translate: running
rutis-host dev: services: greeter (greeter), rutis/loader (host), rutis/sessions (host), translate (translate)
```

- The row `fakes` connects to the fake's binary; `fakes:fake-translate` has it run the plugin `fake-translate`, and that row provides `translate`.
- While the fake is not running, the row `translate` waits for it (`translate: waiting for fakes`) and `fakes` reconnects with backoff (`fakes: disconnected (127.0.0.1:7601: Connection refused (os error 61)); retrying in 0.5s`); once the fake is up, it connects.
- A loopback address needs a token too: with neither side setting one, `fakes: disconnected (auth-rejected: 127.0.0.1: upgrade refused with 401 Unauthorized: credentials required); retrying in 30s`.
- `dev` watches every `.go` file in the project: a change in `dev/fake-translate` rebuilds `greeter` too, but does not restart the fake. After changing the fake, Ctrl-C it in its terminal and run it again.
- `go build ./...` and `go test ./...` compile `dev/fake-translate` too; the template's release workflow builds only `./cmd/greeter`, so the published binaries have no fake.

To inspect the binary, list it under `runtimes.go` and run `rutis-host check rutis.json`. The command reads a host configuration. When calling a Go method, a missing string argument arrives as its zero value (`""`). Validate it in the method if empty input is invalid.

## 8. Publish

- The package name: the module path in `go.mod`; change it to your repository, for example `github.com/you/greeter`, and the import in `cmd/greeter/main.go` with it.
- Push a tag like `v0.1.0`: the template's workflow runs the tests and `rutis-host check`, builds binaries for Linux (x64 / arm64), macOS (x64 / arm64) and Windows x64, and publishes them with `SHA256SUMS` to a GitHub Release.
- The dependency range: the `require github.com/arcships/rutis/go/rutis` in `go.mod` is the lowest version; a binary has the version chosen when it was built compiled in.

How a host installs your plugin: see [rutis-host: How a host installs plugins](rutis-host.en.md#how-a-host-installs-plugins). To run it on another machine, see [the remote section of rutis-host.en.md](rutis-host.en.md#remote-runtimes-and-devices).

## Debugging

`--debug` builds without optimisation (`-gcflags=all=-N -l`) and starts the runtime under [Delve](https://github.com/go-delve/delve): Delve listens on `127.0.0.1:2345`, the program runs as usual, and you set breakpoints once connected. Install Delve first (v1.26.3 is the last version Go 1.24 can install; from v1.27 it needs Go 1.25, and on Go 1.24 `@latest` first downloads a newer Go toolchain. When it finds no `dlv`, `dev --debug` suggests `@latest`; on Go 1.24 write the version as here):

```bash
go install github.com/go-delve/delve/cmd/dlv@v1.26.3
```

```bash
npx @arcships/rutis-host dev --debug
```

In another terminal, connect, set a breakpoint on `Hello` and continue; the runtime stops when `Hello` is called:

```bash
dlv connect 127.0.0.1:2345
```

```
(dlv) break (*Greeter).Hello
(dlv) continue
```

Once stopped, `stack` shows the call stack, `locals` and `print <variable>` the variables.

- To disconnect and leave the runtime running: `exit -c`. A plain `exit` asks whether to end Delve: answer `n`.
- VS Code: in `launch.json`, `{ "type": "go", "request": "attach", "mode": "remote", "host": "127.0.0.1", "port": 2345 }`.
- Each rebuild starts the runtime and Delve again: connect again and set the breakpoints again.
- Delve's address is fixed: under `--debug`, one Go binary runs.
- A Python runtime that `rutis.dev.json` adds reads this terminal then too (see the [Python guide](python-plugin.en.md#debugging)), and Ctrl-C reaches it as well.
- While it is stopped at a breakpoint, the whole runtime waits: calls to the other plugins in this binary wait too.
- On macOS, the first debugging session asks to allow developer tools.
- Tests: `dlv test .` (`rutis-host` on `PATH`, or `RUTIS_HOST`).

## Go's rules

| Topic | Rule |
| --- | --- |
| `Provides` | Says which services the plugin provides and which type provides each (`rutis.MethodsOf[*T]()` lists its exported methods), so the host knows without running the plugin |
| Method names | An exported method's name on the wire has a lower-case first letter (`Hello` → `hello`, `URLFor` → `urlFor`, `HTTPServer` → `httpServer`); `advanced.Rename` changes it (package `github.com/arcships/rutis/go/rutis/advanced`) |
| Method signatures | `func (T) M([ctx context.Context,] args...) ([result,] [error])` |
| Sync or async | `async` by default; `rutis.MethodsOf[*T](rutis.Sync("M"))` marks sync methods. A sync method blocks a Node caller's event loop: keep methods doing I/O `async` |
| `ctx` | `*rutis.Ctx` is a `context.Context`, cancelled when the plugin unloads; goroutines the plugin starts use `ctx.Go(...)` or watch `ctx.Done()`; cleanups at unload go in `ctx.Effect(...)` |
| The call chain | When Node calls your method synchronously and your method calls back into Node synchronously, Node recognises the call chain it is waiting on only if you pass on the ctx you received; with `context.Background()` both sides wait for each other |
| Concurrency | Each incoming call runs on its own goroutine: provided objects must allow concurrent calls; do not hold a lock while calling another service |
| Values | Data (numbers, strings, slices, maps, structs) is copied, field names from the `json` tags; `time.Time`, `[]byte`, `*big.Int`, maps with non-string keys, `map[K]struct{}` (Set) and `advanced.DateTime`, `advanced.Date`, `advanced.TimeOfDay`, `advanced.Decimal`, `advanced.UUID` pass as their own values; integers beyond ±(2^53−1) pass as big integers; functions pass by reference; to pass an object by reference, write `rutis.Ref(v)`. See [Passing values](plugin-api.en.md#passing-values) |
| Errors | A returned `error` crosses processes with its type name (`*QuotaError` → `QuotaError`; implement `Name() string` to choose it); with `Code() string` and `Data() any` it carries a code and data; a panic becomes an error named `Panic`. A received error is a `*rutis.RemoteError` with `Name`, `Message`, `Code`, `Data` |
| Several plugins in a binary | `rutis.Serve(greeter.Plugin, other.Plugin)`: whoever wants your plugin in their own binary imports your package. Under `dev` each plugin is a row of the project itself, all run from the build; the banner names those `rutis.dev.json` writes (`rutis-host dev: running greeter; …`), or all of them when it writes none (`running greeter, other`). A row with the id of one of them that gives a `name` does not get it, and `dev` warns `rutis-host: warning: <directory>/rutis.dev.json: row other: its name ./dev/fake-other.ts is ignored: other is the project's own plugin (go:other)`: to run a fake, leave the real one out of this binary |

## Advanced: plugin API

Plugins as values, the other ways to emit, scopes, filters, objects with methods, the rest of the testing tool: see the [plugin API](plugin-api.en.md).
