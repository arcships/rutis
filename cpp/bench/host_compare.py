"""Compare prebuilt hosts on the same Python services and a single plugin edit."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
from copy import deepcopy
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import threading
import time

import psutil

CONFIG = Path("rutis.json")

COUNTER = '''from rutis import define_plugin

def apply(ctx, config):
    class Counter:
        n = config['seed']
        def next(self):
            self.n += 1
            ctx.emit('counter.changed')
            return self.n
        def value(self): return self.n
    ctx.provide('counter', Counter())

plugin = define_plugin(apply, provides={'counter': {'next': 'sync', 'value': 'sync'}})
'''
RECORD = COUNTER.replace("n = config['seed']", "state = {'count': config['seed']}").replace(
    "self.n", "self.state['count']")

AUDIT = '''from rutis import define_plugin

def apply(ctx, config):
    class Audit:
        n = 0
        def changed(self): self.n += 1
        def count(self): return self.n
    audit = Audit()
    ctx.on('counter.changed', audit.changed)
    ctx.provide('audit', audit)

plugin = define_plugin(apply, provides={'audit': {'count': 'sync'}})
'''


def until(query):
    deadline = time.monotonic() + 12
    while time.monotonic() < deadline:
        if query():
            return
        time.sleep(.01)
    raise TimeoutError("service did not reach the expected state")


def tree():
    process = psutil.Process()
    sizes = []
    for p in [process, *process.children(recursive=True)]:
        try:
            sizes.append(p.memory_info().rss)
        except psutil.NoSuchProcess:
            pass
    return dict(processes=len(sizes), tree_rss_mib=round(sum(sizes)/2**20, 1))


@contextmanager
def measure(result, key):
    done = threading.Event()
    samples = []

    def sample():
        while not done.is_set():
            samples.append(tree()["tree_rss_mib"])
            done.wait(.01)

    worker = threading.Thread(target=sample)
    worker.start()
    start = time.perf_counter()
    try:
        yield
    finally:
        ms = round((time.perf_counter()-start)*1000, 1)
        done.set()
        worker.join()
        last = tree()
        result[key] = dict(ms=ms, peak_tree_rss_mib=max([*samples, last["tree_rss_mib"]]), **last)


class Rust:
    def __init__(self, binary):
        os.environ["RUTIS_FFI_LIB"] = str(binary)
        from rutis.host import Host, RutisFFIError
        self.rejected = RutisFFIError
        self.host = Host.start(config_path=CONFIG)
        assert self.host.wait_ready(10000)["ready"]
        self.pool = ThreadPoolExecutor(max_workers=1)

    def call(self, target):
        return self.host.call(*target.split("."))

    def pending(self):
        future = self.pool.submit(self.call, "welcome.wait")
        return lambda: future.result(timeout=10)

    def reload(self, doc):
        self.host.reload(doc)
        assert self.host.wait_ready(10000)["ready"]

    def close(self):
        self.host.shutdown(deadline_ms=5000)
        self.pool.shutdown()
        self.host.close()


class Cpp:
    rejected = RuntimeError

    def __init__(self, binary):
        self.proc = subprocess.Popen([binary, "run", "--stdio", "--wait-ready"],
                                     stdin=subprocess.PIPE, stdout=subprocess.PIPE, encoding="utf8")
        self.reply()

    def reply(self):
        line = self.proc.stdout.readline()
        assert line.startswith("rutis> "), line
        r = json.loads(line[7:])
        if not r["ok"]:
            raise RuntimeError(r["error"])
        return r["value"]

    def request(self, op, **kwargs):
        self.proc.stdin.write(json.dumps(dict(op=op, **kwargs))+"\n")
        self.proc.stdin.flush()
        return self.reply()

    def call(self, target):
        return self.request("call", target=target)

    def pending(self):
        ticket = self.request("start", target="welcome.wait")
        def finish():
            def poll():
                result = self.request("result", ticket=ticket)
                if result["done"]:
                    assert result["value"] == 42
                return result["done"]
            until(poll)
            return 42
        return finish

    def reload(self, doc):
        self.request("reload")

    def close(self):
        try:
            self.request("shutdown")
            assert self.proc.wait(timeout=10) == 0
        finally:
            if self.proc.poll() is None:
                self.proc.kill()
                self.proc.wait()


def project(work):
    welcome = (work/"cpp/examples/modules/welcome.py").read_text(encoding="utf8")
    Path("welcome.py").write_text(welcome.replace("while not Path", "Path('waiting').touch()\n            while not Path"))
    Path("counter.py").write_text(COUNTER)
    Path("audit.py").write_text(AUDIT)
    doc = dict(format=1, runtimes={"py": {"python": sys.executable}},
               rows=[dict(id=k, name="py:"+k) for k in ("welcome", "counter", "audit")])
    doc["rows"][1]["config"] = {"seed": 0}
    CONFIG.write_text(json.dumps(doc))
    return doc


def run(work, backend, binary):
    doc = project(work)
    result = {}
    trace = result["trace"] = []
    host = None
    try:
        with measure(result, "start_and_read"):
            host = backend(binary)
            assert host.call("welcome.read") == 1
            until(lambda: host.call("audit.count") == 1)
        trace.append("read=1 audit=1")
        pending = host.pending()
        until(Path("waiting").exists)
        invalid = deepcopy(doc)
        invalid["rows"] = "bad rows"
        CONFIG.write_text(json.dumps(invalid))
        try:
            host.reload(invalid)
        except host.rejected as exc:
            result["rejection"] = str(exc).replace(str(Path.cwd()), "<project>")
            assert "config_invalid" in str(exc) or "rows must be an array" in str(exc), exc
        else:
            raise AssertionError("non-array rows accepted")
        finally:
            CONFIG.write_text(json.dumps(doc))
            Path("release").touch()
        assert pending() == 42 and host.call("welcome.read") == 2
        until(lambda: host.call("audit.count") == 2)
        trace.append("invalid rows rejected, pending=42 read=2 audit=2")
        # Both hosts receive the same application-supplied seed. No concurrent
        # writer here. Native state transfer under load has its own regression.
        with measure(result, "edit_and_read"):
            seed = host.call("counter.value")
            Path("record.py").write_text(RECORD)
            doc["rows"][1].update(name="py:record", config={"seed": seed})
            CONFIG.write_text(json.dumps(doc))
            host.reload(doc)
            assert seed == 2 and host.call("welcome.read") == 3
            until(lambda: host.call("audit.count") == 3)
        trace.append("seed=2 read=3 audit=3")
        host.close()
        host = None
        with measure(result, "restart"):
            host = backend(binary)
            assert host.call("counter.value") == 2 and host.call("welcome.read") == 3
            until(lambda: host.call("audit.count") == 1)
        trace.append("restart seed=2 read=3 audit=1")
        # Record this policy difference separately from the shared guarantees.
        duplicate = deepcopy(doc)
        duplicate["rows"].append(duplicate["rows"][1])
        CONFIG.write_text(json.dumps(duplicate))
        try:
            host.reload(duplicate)
        except host.rejected as exc:
            result["duplicate"] = str(exc)
            assert "duplicate row: counter" in str(exc), exc
        else:
            result["duplicate"] = "accepted"
        assert host.call("counter.value") == 3
    finally:
        Path("release").touch()
        if host:
            host.close()
    return result


def compare(work, rounds):
    outputs = {key: [] for key in ("rust", "cmake", "ftlc")}
    sdk = str(work/"python/rutis")
    env = dict(os.environ, RUTIS_PYTHON_PATH=sdk, PYTHONPATH=os.pathsep.join(
        [sdk, os.environ.get("PYTHONPATH","")]), PYTHONDONTWRITEBYTECODE="1")
    # Neither host needs a compiler to run these services.
    tools = ("rustc", "rustup", "cargo", "cl", "g++", "clang++", "ftlc")
    env["PATH"] = os.pathsep.join(p for p in env["PATH"].split(os.pathsep)
                                   if p and not any(shutil.which(t, path=p) for t in tools))
    # Stage the runtime DLLs separately from a MinGW compiler directory.
    if os.name == "nt" and "OPENSSL_ROOT_DIR" in env:
        dlls = work/"target/runtime"
        dlls.mkdir(exist_ok=True)
        for pattern in ("libssl-*.dll", "libcrypto-*.dll"):
            for path in (Path(env["OPENSSL_ROOT_DIR"])/"bin").glob(pattern):
                shutil.copy2(path, dlls)
        env["PATH"] = str(dlls)+os.pathsep+env["PATH"]
    assert not any(shutil.which(t, path=env["PATH"]) for t in tools)
    for key in ("FTLC", "FTLC_SOURCE", "RUTIS_FFI_LIB"):
        env.pop(key, None)
    hosts = [("rust", "target/debug/rutis_ffi.dll"),
             ("cmake", "target/build/cpp/rutis-host.exe"),
             ("ftlc", "target/ftlc/bin/rutis-host.exe")]
    traces = set()
    for i in range(rounds):
        for name, binary in hosts:
            with tempfile.TemporaryDirectory(prefix="rutis hosts ") as folder:
                output = work/(name+"-trace.json")
                cmd = [sys.executable, "-B", Path(__file__).resolve(), work, "--case", name,
                       "--binary", work/binary, "--out", output]
                subprocess.run(cmd, cwd=folder, env=env, timeout=75, check=True)
                row = json.loads(output.read_text())
                outputs[name].append(row)
                traces.add(tuple(row["trace"]))
                print(name, row["edit_and_read"], row["duplicate"], flush=True)
        hosts.append(hosts.pop(0))
    assert len(traces) == 1
    print("PASS", *traces.pop(), sep=" / ")
    (work/"hosts.json").write_text(json.dumps(outputs, indent=2)+"\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("work", type=Path, help="export produced by core_compare.py")
    parser.add_argument("--rounds", type=int, default=3)
    parser.add_argument("--case", choices=["rust", "cmake", "ftlc"])
    parser.add_argument("--binary", type=Path)
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    if not __debug__:
        parser.error("assertions must be enabled")
    if args.case:
        args.out.write_text(json.dumps(run(args.work, Rust if args.case == "rust" else Cpp, args.binary)))
    else:
        if args.rounds < 1:
            parser.error("use at least one round")
        compare(args.work.resolve(), args.rounds)
