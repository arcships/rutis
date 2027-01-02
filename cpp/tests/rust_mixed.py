"""Two real Rust packages, one host. Only author subprocesses can see Cargo."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

import psutil

from host_session import session
from rust_workflow import CPP, change, clients
from rust_native_workflow import IMAGE


def build(root, author, user):
    author(root, "new", "meter", "--kind", "rust-native")
    meter = root / "meter"
    lib = meter / "meter/src/lib.rs"
    change(lib, '"calls", "pid"', '"calls", "pid", "hold", "broken", "shape"')
    change(lib, '            "pid" =>', '''            "shape" => ctx.state(),
            "hold" => {
                std::fs::write("waiting", "")?;
                for _ in 0..3000 {
                    if ctx.cancelled() { return Err("cancelled".into()); }
                    if std::path::Path::new("resume").exists() {
                        Self::record(ctx)?;
                        return Ok(json!(42));
                    }
                    std::thread::sleep(std::time::Duration::from_millis(5));
                }
                Err("hold deadline".into())
            }
            "broken" => {
                Self::record(ctx)?;
                panic!("after staged write")
            }
            "pid" =>''')
    change(lib, 'Self::STATE_VERSION => Ok(state),', '''Self::STATE_VERSION => Ok(state),
            2 => Ok(json!({"calls":state["stats"]["total"]})),''')
    author(meter, "build")
    author(meter, "publish")
    binary = meter / "meter/bin" / IMAGE
    v1 = binary.read_bytes()
    change(lib, 'STATE_VERSION: u32 = 1', 'STATE_VERSION: u32 = 2')
    change(lib, '["calls"]', '["stats"]["total"]')
    change(lib, '{"calls": 0}', '{"stats":{"total":0}}')
    change(lib, '2 => Ok(json!({"calls":state["stats"]["total"]})),',
           '1 => Ok(json!({"stats":{"total":state["calls"]}})),')
    author(meter, "build", "--locked")
    v2 = binary.read_bytes()
    change(lib, 'STATE_VERSION: u32 = 2', 'STATE_VERSION: u32 = 7')
    change(lib, '1 => Ok(json!({"stats":{"total":state["calls"]}})),', '')
    author(meter, "build", "--locked")
    unsupported = binary.read_bytes()

    author(root, "new", "reader", "--kind", "rust", "--uses", "meter")
    reader = root / "reader"
    author(reader, "add", "meter@1.0.0")
    change(reader / "reader/src/main.rs", 'ctx.call("meter", "next"', 'ctx.call("meter", "calls"')
    author(reader, "build")
    author(reader, "publish")
    user(root, "new", "mixed")
    app = root / "mixed"
    user(app, "add", "reader@1.0.0")
    user(app, "install", "--frozen")
    user(app, "verify")
    assert (app / ".rutis/packages/meter/bin" / IMAGE).read_bytes() == v1
    return app, v1, v2, unsupported


def runtime(user):
    default = user.tool.parents[1] / "bin" / ("rutis-host.exe" if os.name == "nt" else "rutis-host")
    return Path(user.env.get("RUTIS_HOST", default))


def wrong_inputs(root, author, user, v1, env):
    # Real libraries with the wrong symbol and entry return code. Do not
    # invoke a deliberately invalid machine-level calling convention.
    path = root / "invalid"
    binding = path / "other/bin" / IMAGE
    binding.parent.mkdir(parents=True, exist_ok=True)
    (path / "rutis.json").write_text(json.dumps({
        "runtimes": {"rust-native": {}},
        "rows": [{"id": "other", "name": "rust-native:other"}]}))
    for symbol, message in [("rutis_native_v2", "missing rutis_native_v1"),
                            ("rutis_native_v1", "incompatible native Rust module"),
                            (None, "native Rust module name mismatch")]:
        if symbol:
            code = ('#[no_mangle] pub extern "C" fn ' + symbol +
                    '(_: *const std::ffi::c_void) -> i32 { 0 }')
            subprocess.run(["rustc", "--crate-type=cdylib", "--crate-name", "probe", "-o", binding, "-"],
                           text=True, input=code, env=author.env, cwd=path, timeout=90, check=True)
        else:
            binding.write_bytes(v1)
        result = subprocess.run([runtime(user), "invoke", "other.pid", "[]"], cwd=path, env=env,
                                capture_output=True, text=True, timeout=25)
        assert result.returncode == 1 and message in result.stderr, (message, result)
        assert not list(Path(env["TMPDIR"]).glob("rutis-native-*"))
    print("PASS missing symbol, incompatible entry and mismatched module identity", flush=True)


def images(process):
    if sys.platform == "darwin":
        listing = subprocess.check_output(["/usr/sbin/lsof", "-Fn", "-p", str(process.pid)],
                                          text=True, timeout=10)
        paths = [line[1:] for line in listing.splitlines() if line.startswith("n/")]
    else:
        paths = [m.path for m in process.memory_maps()]
    return {Path(p).resolve() for p in paths if "rutis-native-" in p and IMAGE in p}


def wait_image(process, stage, old):
    deadline = time.monotonic() + 8
    while True:
        files = {path.resolve() for path in stage.glob("rutis-native-*/" + IMAGE)}
        mapped = images(process)
        if (len(files) == 1 and files == mapped and not old & mapped
                and len(list(stage.glob("rutis-native-*"))) == 1):
            return files
        assert time.monotonic() < deadline, (files, mapped, old)
        time.sleep(.03)


def exercise(app, user, stage, env, versions, unsupported):
    cfg = app / "rutis.json"
    saved = cfg.read_bytes()
    doc = json.loads(saved)
    doc["rows"].append({"group": True, "id": "tenant", "instanced": True, "config": [
        {"id": "local_meter", "name": "rust-native:meter"}]})
    cfg.write_text(json.dumps(doc))
    binary = app / ".rutis/packages/meter/bin" / IMAGE
    # Explicit reloads make the commit boundary deterministic. The separate
    # native workflow covers watcher and transactional package activation.
    p = subprocess.Popen([runtime(user), "run", "--stdio", "--wait-ready"], cwd=app, env=env,
                         stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                         encoding="utf8", errors="replace")
    _, read, request, call, generation = session(p, "meter")
    proc = psutil.Process(p.pid)
    refresh = ["meter", "local_meter"]

    def local(who, method, *args):
        return request("call", instance=who, service="meter", method=method, args=args)

    try:
        assert json.loads(read()[7:])["ok"]
        child = call("reader.pid")
        assert call("meter.pid") == proc.pid != child
        children = {c.pid: c for c in proc.children()}
        expected = {child}
        if sys.platform == "darwin":
            # One private group leader guards the process plugin. The native
            # plugin must still live in this host, with no process of its own.
            leader = os.getpgid(child)
            assert leader not in (child, proc.pid) and leader in children, children
            guard = children[leader]
            assert os.getpgid(leader) == leader and guard.cmdline()[-2:] == [
                "-c", "read -r line || kill -KILL -- -$$"], guard
            expected.add(leader)
        assert set(children) == expected, children
        assert call("reader.read") == 0
        assert call("reader.measure", "e\u0301") == 1
        print(f"PASS mixed host/native PID {proc.pid}, process PID {child}, process -> native", flush=True)
        for who in ("alice", "bob"):
            call("rutis/loader.create_instance", "tenant", who)
        assert local("bob", "measure", "e\u0301") == 1
        for _ in range(9):
            assert local("alice", "measure", "x") == 1
        request("reload", refresh=refresh)
        active = wait_image(proc, stage, set())
        for i in range(6):
            old = generation()
            (app/"waiting").unlink(missing_ok=True)
            (app/"resume").unlink(missing_ok=True)
            ticket = request("start", target="meter.hold")
            for _ in range(500):
                if (app/"waiting").exists():
                    break
                time.sleep(.01)
            assert (app/"waiting").exists()
            assert local("alice", "measure", "x") == 1
            assert local("bob", "calls") == 1
            binary.write_bytes(versions[(i+1) % 2])
            request("reload", refresh=refresh, fail="state busy")
            assert generation() == old
            (app/"resume").touch()
            for _ in range(500):
                r = request("result", ticket=ticket)
                if r["done"]:
                    break
                time.sleep(.01)
            assert r == {"done": True, "value": 42}, r
            assert call("reader.read") == i+1
            call("meter.broken", fail="panicked")
            assert call("meter.calls") == i+1
            if i == 0:
                binary.write_bytes(unsupported)
                request("reload", refresh=refresh, fail="unsupported state version")
                assert generation() == old and call("reader.read") == 1
                assert images(proc) == active
                binary.write_bytes(versions[1])
            request("reload", refresh=refresh)
            active = wait_image(proc, stage, active)
            assert generation() != old
            def shape(n):
                return {"stats": {"total": n}} if i % 2 == 0 else {"calls": n}
            assert call("meter.shape") == shape(i+1)
            assert local("alice", "shape") == shape(i+10)
            assert local("bob", "shape") == shape(1) and call("reader.read") == i+1
        for who in ("alice", "bob"):
            call("rutis/loader.close_instance", who)
        request("shutdown")
        assert p.wait(timeout=20) == 0
        assert not psutil.wait_procs(list(children.values()), timeout=5)[1]
        assert not list(stage.glob("rutis-native-*"))
        print("PASS 6 busy swaps, 2 tenants, v1 <-> v2, unsupported v7, panic, images and files retired",
              flush=True)
    finally:
        if p.poll() is None:
            (app/"resume").touch()
            p.stdin.close()
            p.wait(timeout=20)
        cfg.write_bytes(saved)
        binary.write_bytes(versions[0])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("host")
    parser.add_argument("--tool", type=Path, default=CPP/"tools/rutis.py")
    args = parser.parse_args()
    args.tool = args.tool.resolve()
    if not __debug__:
        parser.error("enable assertions")
    with tempfile.TemporaryDirectory(prefix="rutis mixed ") as tmp:
        root = Path(tmp).resolve()
        stage = root / "stage"
        stage.mkdir()
        author, user = clients(root, args)
        app, v1, v2, unsupported = build(root, author, user)
        env = dict(user.env, TEMP=str(stage), TMP=str(stage), TMPDIR=str(stage))
        if sys.platform == "darwin":
            # The real v1 image used by the identity probe needs its matching std.
            lib, = (app/".rutis/packages/meter/bin").glob("libstd-*.dylib")
            invalid = root/"invalid/other/bin"
            invalid.mkdir(parents=True)
            (invalid/lib.name).write_bytes(lib.read_bytes())
        wrong_inputs(root, author, user, v1, env)
        exercise(app, user, stage, env, (v1, v2), unsupported)
        user(app, "verify")
        assert user(app, "invoke", "reader.read") == "0"
        assert all(x.lower() in {"rutis-host", "rutis-host.exe"}
                   for x in (root/"launch.log").read_text().splitlines())


if __name__ == "__main__":
    main()
