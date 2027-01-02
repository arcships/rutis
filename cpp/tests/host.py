"""Black-box tests using the unmodified SDKs in this checkout."""
import json
import os
import py_compile
from pathlib import Path
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
HOST = Path(sys.argv[1]).resolve()
MODE = sys.argv[2] if len(sys.argv) > 2 else "py"
ENV = dict(os.environ, RUTIS_PYTHON_PATH=str(ROOT / "python/rutis"), PYTHONDONTWRITEBYTECODE="1")

CLOCK = """
from rutis import define_plugin

def apply(ctx, config):
    class Clock:
        def now(self): return config['time']
        def error(self): raise ValueError('broken clock')
    ctx.effect(lambda: record('first'))
    ctx.provide('clock', Clock())
    ctx.effect(lambda: record('last'))
    ctx.on('time', lambda: config['time'])
    async def layer(value, next):
        return "clock(" + await next() + ")"
    ctx.on('layers', layer)
    if config['time'] == 13: raise ValueError('rejected time')

def record(line):
    with open('cleanups.txt', 'a') as f: print(line, file=f)

plugin = define_plugin(apply, provides={'clock': {'now': 'sync', 'error': 'sync'}},
    config={'type':'object', 'properties':{'time':{'type':'integer', 'default':7}}})
"""
READER = """
from rutis import define_plugin

def apply(ctx, config):
    clock = ctx.use('clock')
    class Reader:
        async def now(self): return clock.now()
        async def event(self): return await ctx.serial('time')
        async def filtered(self): return await ctx.filter(lambda d: d['row']=='provider').serial('time')
        async def waterfall(self): return await ctx.waterfall('layers','ok', terminal=lambda x: x)
        async def fail(self): return clock.error()
    ctx.provide('reader', Reader())

plugin = define_plugin(apply, inject=['clock'])
"""
NODE = """
import {definePlugin} from 'SDK'
export default definePlugin({
  inject: ['clock'],
  apply(ctx) {
    const clock = ctx.use('clock')
    ctx.provide('reader', {
      async now() { return clock.now() },
      async event() { return await ctx.serial('time') },
      async filtered() { return await ctx.filter(d => d.row === 'provider').serial('time') },
      async waterfall() { return await ctx.waterfall.with(x => x)('layers','ok') },
      async fail() { return clock.error() }
    })
  }
})
"""

def receive(child):
    while line := child.stdout.readline():
        if line.startswith("rutis> "):
            return json.loads(line[7:])
    raise AssertionError(f"host closed stdout, status {child.poll()}")


def request(child, op, *, ok=True, **fields):
    child.stdin.write(json.dumps({"op": op, **fields}) + "\n")
    child.stdin.flush()
    reply = receive(child)
    assert reply["ok"] is ok, reply
    return reply["value" if ok else "error"]


def test(here):
    (here / "clock_plugin.py").write_text(CLOCK)
    (here / "reader.py").write_text(READER)
    (here / "independent.py").write_text("""
from rutis import define_plugin
def apply(ctx, config):
    loader = ctx.use("rutis/loader")
    class Manager:
        async def create(self): return await loader.create({"name": "py:extra"})
        async def reload(self, id): return await loader.reload(id)
        async def remove(self, id): return await loader.remove(id)
        async def snapshot(self): return await loader.status()
    ctx.provide("manager", Manager())
plugin = define_plugin(apply, inject=["rutis/loader"])
""")
    extra = here / "extra.py"
    extra.write_text("""
from rutis import define_plugin
def apply(ctx, config):
    class Extra:
        def value(self): return 21
    ctx.provide("extra", Extra())
plugin = define_plugin(apply)
""")
    rt = {"py": {"python": sys.executable}}
    reader = {"id": "reader", "name": "py:reader"}
    if MODE == "node":
        (here / "package.json").write_text('{"type":"module"}')
        (here / "reader.mjs").write_text(NODE.replace("SDK", (ROOT / "node/rutis/src/index.mjs").as_uri()))
        rt["node"] = {"runtime": str(ROOT / "node/rutis-runtime")}
        reader["name"] = "./reader.mjs"
    if MODE == "go":
        binary = here / ("weather.exe" if os.name == "nt" else "weather")
        subprocess.run(["go", "build", "-o", binary, "./internal/fixtures/weather"],
                       cwd=ROOT / "go/rutis", check=True, timeout=120)
        rt["go"] = {"binaries": [str(binary)], "restart": "on-failure"}
        reader["name"] = "go:weather"
        (here / "callback.py").write_text("""
from rutis import define_plugin
def apply(ctx, config):
    weather = ctx.use("weather")
    class Callback:
        def days(self): return weather.each(lambda day: day.upper())
        def binary(self): return list(weather.echo(b'abc'))
    ctx.provide("callback", Callback())
plugin = define_plugin(apply, inject=["weather"])
""")
    provider = {"id": "provider", "name": "py:clock_plugin"}
    rows = [reader, {"id": "other", "name": "py:independent"}, provider]
    if MODE == "go":
        rows.append({"id": "callback", "name": "py:callback"})
    config = {"format": 1, "runtimes": rt, "rows": rows}
    file = here / "rutis.json"

    def save():
        file.write_text(json.dumps(config), encoding="utf-8")

    save()
    report = subprocess.run([HOST, "check", "--strict", "--json", file], env=ENV,
                            capture_output=True, text=True, timeout=30)
    assert report.returncode == 0, report
    assert json.loads(report.stdout)[0]["inject"] == ["clock"]
    assert not (here / "cleanups.txt").exists(), "check applied a plugin"
    child = subprocess.Popen([HOST, "run", "--stdio", file], env=ENV,
                             stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, encoding="utf-8")
    try:
        initial = receive(child)["value"]
        assert all(r["state"] == "running" for r in initial["rows"].values()), initial
        def check_time(n):
            if MODE == "go":
                assert request(child, "call", target="weather.today") == f"Oslo at {n}"
                assert request(child, "call", target="weather.later") == "Oslo later"
                assert "forecast" in initial["services"]
                assert request(child, "call", target="callback.days") == ["MON", "TUE"]
                assert request(child, "call", target="callback.binary") == [97,98,99]
            else:
                assert request(child, "call", target="reader.now") == n
                assert request(child, "call", target="reader.event") == n
                assert request(child, "call", target="reader.filtered") == n
                assert request(child, "call", target="reader.waterfall") == "clock(ok)"
                assert "broken clock" in request(child, "call", target="reader.fail", ok=False)
        check_time(7)
        row = request(child, "call", target="manager.create")
        assert len(row)==8 and json.loads(file.read_text())["rows"][-1]["id"]==row
        assert request(child, "call", target="extra.value")==21
        extra.write_text(extra.read_text().replace("return 21", "return 42"))
        request(child, "call", target="manager.reload", args=[row])
        assert request(child, "call", target="extra.value")==42
        snapshot = request(child, "call", target="manager.snapshot")
        assert {"name": "extra", "provider": row} in snapshot["services"]
        request(child, "call", target="manager.remove", args=[row])
        assert "extra" not in request(child, "status")["services"]
        assert json.loads(file.read_text()) == config
        provider["config"] = {"time": 12}
        save()
        changed = request(child, "reload")
        assert initial["runtimes"] == changed["runtimes"]
        assert initial["rows"]["other"] == changed["rows"]["other"]
        assert initial["rows"]["reader"] != changed["rows"]["reader"]
        assert (here / "cleanups.txt").read_text().splitlines() == ["last","first"]
        check_time(12)
        for invalid, message in [("12", "integer"), (13, "rejected time")]:
            provider["config"]["time"] = invalid
            save()
            assert message in request(child, "reload", ok=False)
            retained = request(child, "status")
            failure = retained.pop("last_reload")
            assert failure["retained"] and message in failure["error"], failure
            assert retained == changed, "rollback replaced a live instance"
            check_time(12)
        assert (here / "cleanups.txt").read_text().splitlines() == ["last", "first"] * 2
        provider["disabled"] = True
        save()
        waiting = request(child, "reload")
        assert "last_reload" not in waiting, waiting
        assert waiting["rows"]["reader"]["missing"] == ["clock"], waiting
        assert "clock" not in waiting["services"]
        provider.pop("disabled")
        provider["config"]["time"] = 9
        save()
        request(child, "reload")
        check_time(9)
        if MODE == "go":
            request(child, "call", target="weather.crash", ok=False)
            end = time.monotonic() + 12
            while time.monotonic() < end:
                after = request(child, "status")
                if after["rows"]["reader"]["state"] == "running":
                    break
                time.sleep(0.05)
            assert after["runtimes"]["py"] == initial["runtimes"]["py"], after
            assert after["runtimes"]["go-weather"] != initial["runtimes"]["go-weather"], after
            assert after["rows"]["other"] == initial["rows"]["other"], after
            check_time(9)
        request(child, "shutdown")
        child.stdin.close()
        assert child.wait(timeout=10) == 0
        assert (here / "cleanups.txt").read_text().splitlines() == ["last", "first"] * 4
    finally:
        if child.poll() is None:
            child.stdin.close()
            try:
                child.wait(timeout=5)
            except subprocess.TimeoutExpired:
                child.kill()
                child.wait()


def watch(here):
    source = here / "clock_plugin.py"
    # With a pre-existing .pyc, Python can reuse an older same-size source
    # from the same second even with -B. The runtime must see the new bytes.
    original = CLOCK.replace("def now(self): return config['time']", "def now(self): return 00 + config['time']")
    source.write_text(original)
    second = int(time.time()) - 10
    os.utime(source, (second, second))
    py_compile.compile(str(source), doraise=True)
    file = here / "rutis.dev.json"
    config = {"runtimes": {"py": {"python": sys.executable}}, "rows": [
        {"id": "clock", "name": "py:clock_plugin"}]}
    file.write_text(json.dumps(config))
    with subprocess.Popen([HOST, "dev", here, "--stdio"], env=ENV, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, text=True, encoding="utf-8") as child:
        initial = receive(child)["value"]

        def until(expected):
            end = time.monotonic() + 8
            while time.monotonic() < end:
                if request(child, "call", target="clock.now") == expected:
                    return
                time.sleep(0.1)
            raise AssertionError(f"watcher failed to publish {expected}")

        until(7)
        source.write_text(original.replace("return 00 +", "return 10 +"))
        os.utime(source, (second + 0.5, second + 0.5))
        until(17)
        refreshed = request(child, "status")
        assert initial["runtimes"]["py"] != refreshed["runtimes"]["py"]
        assert list(refreshed["runtimes"]) == ["py"]
        config["rows"][0]["config"] = {"time": 20}
        file.write_text(json.dumps(config))
        until(30)
        assert refreshed["runtimes"] == request(child, "status")["runtimes"]
        request(child, "shutdown")
        assert child.wait(timeout=10) == 0


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="rutis host ") as temp:
        if MODE == "watch":
            watch(Path(temp))
        else:
            test(Path(temp))
    print(f"{MODE} lifecycle and calls passed")
