"""Rehearse the host switch with a disposable locked project. Never touch a running user service."""
import argparse
from collections import Counter
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess as sp
import sys
import tempfile
import time

import psutil
from ecosystem import Tool, registry
from host import HOST, receive, request
from consumer import loaded_modules
from signals import options, signal_group

PROBE = '''
import os, json
from pathlib import Path
from rutis import define_plugin

def apply(ctx, cfg):
    file = Path(__file__).with_name("balance")
    version = ctx.use("versions")
    def value():
        return int(file.read_text()) + version.major()
    class Balance:
        def read(self):
            return value()
    ctx.provide("balance", Balance())
    def record(phase, n):
        with open(os.environ["RUTIS_DRILL_OUT"], "a") as out:
            out.write(json.dumps([phase, os.getpid(), n]) + "\\n")
    ctx.effect(lambda: record("end", 0))
    record("ready", value())

plugin = define_plugin(apply, inject=["versions"], provides={"balance":{"read":"sync"}})
'''


def hashes(base):
    return {p.relative_to(base).as_posix(): hashlib.sha256(p.read_bytes()).hexdigest()
            for p in sorted(base.rglob("*")) if p.is_file() and "__pycache__" not in p.parts}


def runtime_info(child, env):
    parent = psutil.Process(child.pid)
    children = parent.children(recursive=True)
    loaded = loaded_modules(parent)
    executables = sorted([proc.name() for proc in children])
    assert all(Path(n).stem.lower() not in {"cargo", "rustc", "rustup", "rutis-host"} for n in executables), executables
    assert not any(n.startswith(("librutis", "rutis_ffi", "rutis.dll")) for n in loaded), loaded
    assert not any(shutil.which(c, path=env["PATH"]) for c in ("cargo","rustc"))
    return dict(children=executables, loaded=loaded), children


@contextmanager
def running(program, cwd, env, name, evidence, *, legacy=False):
    path = cwd.parent / (name + ".events")
    log = cwd.parent / (name + ".log")
    command = [program, "run"] + ([] if legacy else ["--stdio"])
    with log.open("wb") as trace:
        with sp.Popen(command, cwd=cwd, env=dict(env, RUTIS_DRILL_OUT=str(path)),
                      stdin=sp.DEVNULL if legacy else sp.PIPE, stdout=trace if legacy else sp.PIPE,
                      stderr=trace, text=True, encoding="utf8", **options()) as child:
            try:
                deadline = time.monotonic() + 30
                while not path.exists() or not path.read_bytes().endswith(b"\n"):
                    if child.poll() is not None or time.monotonic() > deadline:
                        raise AssertionError((name, child.poll(), log.read_text(errors="replace")[-1200:]))
                    time.sleep(.03)
                record = json.loads(path.read_bytes())
                assert record[0] == "ready" and record[2] == 42, record
                if not legacy:
                    status = receive(child)
                    assert status["ok"], status
                    assert request(child, "call", target="balance.read") == 42
                info, children = runtime_info(child, env)
                assert record[1] in {p.pid for p in children}, info
                assert any(Path(p).stem.lower() in {"node","node-mainthread"} for p in info["children"]), info
                evidence[name] = dict(value=record[2], **info)
                yield child
                if legacy:
                    signal_group(child, "interrupt", [p.pid for p in children])
                else:
                    request(child, "shutdown")
                try:
                    status = child.wait(15)
                except sp.TimeoutExpired as error:
                    raise AssertionError((name, "shutdown timed out", log.read_text(errors="replace")[-1200:])) from error
                assert status == 0, (name, status, log.read_text(errors="replace")[-1200:])
                _, alive = psutil.wait_procs(children, timeout=5)
                assert not alive, alive
                records = [json.loads(line) for line in path.read_bytes().splitlines()]
                starts = Counter(pid for phase,pid,n in records if phase=="ready" and n==42)
                stops = Counter(pid for phase,pid,n in records if phase=="end" and n==0)
                assert starts == stops and len(records) == 2 * starts.total(), records
                assert starts.total() == (2 if name == "offline" else 1), records
                evidence[name]["starts"] = starts.total()
                evidence[name]["cleanups"] = stops.total()
                print("PASS", name, "balance=42", info["children"], "all stopped", flush=True)
            finally:
                if child.poll() is None:
                    child.kill()
                    child.wait()


def exercise(root, opts):
    if opts.report:
        opts.report.write_text('{"state":"incomplete"}\n',encoding="utf8")
    tool = Tool(opts.tool.resolve(), root)
    env = tool.env
    env["PATH"] = os.pathsep.join(d for d in env["PATH"].split(os.pathsep)
                                  if d and not any(shutil.which(n, path=d) for n in ("rustc","cargo")))
    for name in ("PYTHONPATH", "CARGO", "CARGO_HOME", "RUSTUP_HOME", "RUSTC", "NODE_PATH", "RUTIS_FFI_LIB",
                 "RUTIS_NAPI_ADDON", "RUTIS_BUN_RUNTIME", "RUTIS_DEV"):
        env.pop(name, None)
    sdk = HOST.parent.parent
    env["RUTIS_PYTHON_PATH"] = str(sdk / "python")
    env["RUTIS_NODE_RUNTIME"] = str(sdk / "share/rutis/bindings/node/rutis-runtime")
    assert Path(env["RUTIS_NODE_RUNTIME"], "node_modules/tsx").is_dir(), "install Node dependencies in the staged SDK"
    assert Path(env["RUTIS_PYTHON_PATH"], "rutis").is_dir()
    old = root / "legacy"
    candidate = root / "candidate"
    (old / "plugins").mkdir(parents=True)
    (old / "plugins/ledger.py").write_text(PROBE)
    (old / "plugins/balance").write_bytes(b"41\n")
    (old / "plugins/uv.lock").write_bytes(b"version = 1\n")
    (old / "package.json").write_bytes(b'{"name":"drill","private":true}\n')
    config = dict(format=1, id="shop", runtimes={"node": {}, "py": {"python": sys.executable, "project": "plugins"}},
                  installed={"rutis-version-probe": {"from": "npm:rutis-version-probe"}},
                  rows=[{"id": "versions", "name": "rutis-version-probe"}, {"id": "ledger", "name": "py:ledger"}])
    (old / "rutis.json").write_text(json.dumps(config))
    result = {"legacy_exe": hashlib.sha256(opts.legacy.read_bytes()).hexdigest(),
              "host_exe": hashlib.sha256(HOST.read_bytes()).hexdigest(), "steps": {}}
    history = result["steps"]
    with registry(opts.assets) as url:
        env.update(PIP_INDEX_URL=url+"/simple", npm_config_registry=url+"/")
        npm = shutil.which("npm.cmd" if os.name == "nt" else "npm")
        sp.run([npm, "install", "--save-exact", "--no-audit", "--no-fund", "--ignore-scripts",
                "--no-bin-links", "rutis-version-probe@1.0.0"], cwd=old, env=env, check=True, timeout=90)
        before = hashes(old)
        with running(opts.legacy, old, env, "legacy", history, legacy=True):
            pass
        assert hashes(old) == before
        tool(old, "migrate", candidate)
        tool(candidate, "verify")
        migration = json.loads((candidate/"rutis.migration.json").read_bytes())
        compared = migration["verified"]["rutis_version_probe"]["integrity"]
        assert "node_modules/rutis-version-probe" in compared and (not opts.assets or "node_modules/semver" in compared)
        result["npm_integrity"] = compared
        locked = hashes(candidate)
        for f in ("package-lock.json", "plugins/uv.lock", "plugins/balance", "plugins/ledger.py"):
            assert before[f] == locked[f], f
        # Only the candidate touches its copy. A failed launch cannot change
        # the original lock, bytes or service. Fail before accepting writes.
        with running(HOST, candidate, env, "candidate", history):
            pass
        broken = root / "rejected"
        shutil.copytree(candidate, broken)
        (broken / "plugins/balance").write_bytes(b"invalid\n")
        with (root / "reject.log").open("wb") as trace:
            stopped = sp.run([HOST, "invoke", "balance.read", "[]"], cwd=broken, env=env,
                             stdout=trace, stderr=trace, timeout=45)
        message = (root / "reject.log").read_text(errors="replace")
        assert stopped.returncode and ("ledger" in message or "balance" in message), message
        assert hashes(old) == before
        history["rejected"] = {"exit": stopped.returncode}
        with running(opts.legacy, old, env, "rollback", history, legacy=True):
            pass
        assert hashes(old) == before
    env.update(npm_config_offline="true", PIP_NO_INDEX="1")
    tool(candidate, "install", "--frozen")
    tool(candidate, "verify")
    after = hashes(candidate)
    for name in ("rutis.lock", "rutis.json", "plugins/balance", "plugins/uv.lock", "package-lock.json"):
        assert after[name] == locked[name], name
    if opts.rust:
        program = candidate / opts.rust.name
        shutil.copy2(opts.rust, program)
        file = candidate / "rutis.json"
        doc = json.loads(file.read_bytes())
        doc["runtimes"]["rust"] = {"binaries": ["./" + program.name]}
        doc["rows"].append({"id":"weather", "name":"rust:weather"})
        file.write_text(json.dumps(doc))
    with running(HOST, candidate, env, "offline", history) as child:
        if opts.rust:
            assert request(child, "call", target="weather.today") == "rust"
        source = candidate / "plugins/ledger.py"
        source.write_text(PROBE.replace("return value()", "return value() + 1"))
        before_hot = request(child, "status")
        hot = request(child, "reload", refresh=["ledger"])
        if opts.rust:
            assert hot["rows"]["weather"] == before_hot["rows"]["weather"]
            assert hot["runtimes"]["rust-weather"] == before_hot["runtimes"]["rust-weather"]
        assert request(child, "call", target="balance.read") == 43
        if opts.rust:
            assert request(child, "call", target="weather.today") == "rust"
    assert hashes(old) == before
    result["original"] = {f: before[f] for f in ("rutis.json", "plugins/balance", "plugins/uv.lock", "package-lock.json")}
    result["frozen_lock"] = locked["rutis.lock"]
    result.update(state="complete", hot_value=43, original_unchanged=True,
                  rust_plugin=hashlib.sha256(opts.rust.read_bytes()).hexdigest() if opts.rust else None)
    if opts.report:
        opts.report.write_text(json.dumps(result, indent=2) + "\n", encoding="utf8")
    print("PASS original bytes intact, failed admission, cold rollback, offline restart and source reload=43")


if __name__ == "__main__":
    if not __debug__:
        raise SystemExit("enable assertions")
    if os.name == "nt":
        # A CI launcher can mark Ctrl-C ignored. That flag is inherited
        # even by the legacy host's private console. Reset it in this test
        # process before spawning the host. Ctrl-Break also terminates the
        # plugin processes before they can acknowledge their cleanups.
        import ctypes
        kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        if not kernel.SetConsoleCtrlHandler(None, False):
            raise ctypes.WinError(ctypes.get_last_error())
    parser = argparse.ArgumentParser()
    parser.add_argument("host", type=Path)
    parser.add_argument("--tool", type=Path, default=HOST.parent.parent / "tools/rutis.py")
    parser.add_argument("--legacy", type=lambda x: Path(x).resolve(), required=True)
    parser.add_argument("--rust", type=Path)
    parser.add_argument("--assets", type=Path)
    parser.add_argument("--report", type=Path)
    with tempfile.TemporaryDirectory(prefix="rutis switchover ") as tmp:
        exercise(Path(tmp).resolve(), parser.parse_args())
