"""Install, run, relocate and remove a staged CMake distribution in a fresh prefix."""
from collections import Counter
from contextlib import contextmanager
import argparse
import hashlib
import json
import os
import platform
import re
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import threading

import psutil
from host import receive, request

WIN = sys.platform == "win32"
MAC = sys.platform == "darwin"

PLUGIN = """
from rutis import define_plugin

def apply(ctx, cfg):
    source = ctx.use("weather")
    math = ctx.use("math")
    class Reader:
        def get(self):
            return [source.today(), math.plus(41)]
    ctx.provide("answer", Reader())
plugin = define_plugin(apply, inject=["weather","math"], provides={"answer":{"get":"sync"}})
"""
SERVICE = """
import { definePlugin } from 'SDK'
export default definePlugin({
  provides: { math: { plus: 'sync' } },
  apply(ctx) { ctx.provide('math', { plus(n) { return n + 1 } }) }
})
"""


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def env_for(sdk):
    paths = [sdk / "bin", Path(sys.executable).parent, Path(shutil.which("node")).resolve().parent]
    if WIN:
        paths.append(Path(os.environ["SystemRoot"]) / "System32")
    elif any(shutil.which("cargo", path=str(p)) or shutil.which("rustc", path=str(p)) for p in paths):
        # Some Linux distributions put node and cargo in the same directory.
        node = sdk / "bin/node"
        node.symlink_to(Path(shutil.which("node")).resolve())
        paths = [sdk / "bin"]
    env = {k:v for k,v in os.environ.items() if k.upper() in {
        "SYSTEMROOT", "SYSTEMDRIVE", "WINDIR", "COMSPEC", "PATHEXT", "TEMP", "TMP", "TMPDIR",
        "USERPROFILE", "LANG", "LC_ALL", "HOME", "PROCESSOR_ARCHITECTURE", "RUTIS_TEST_TIME_SCALE"}}
    env.update(PATH=os.pathsep.join(map(str, paths)), PYTHONNOUSERSITE="1", PYTHONDONTWRITEBYTECODE="1",
               RUTIS_PYTHON_PATH=str(sdk/"python"), RUTIS_NODE_RUNTIME=str(sdk/"share/rutis/bindings/node/rutis-runtime"))
    assert not any(shutil.which(tool, path=env["PATH"]) for tool in ("cargo","rustc"))
    return env


def dependencies(exe):
    if WIN and shutil.which("objdump"):
        lines = subprocess.check_output(["objdump", "-p", exe], text=True, errors="replace").splitlines()
        return sorted(line.split("DLL Name:")[1].strip() for line in lines if "DLL Name:" in line)
    if WIN and shutil.which("dumpbin"):
        lines = subprocess.check_output(["dumpbin", "/nologo", "/dependents", exe], text=True, errors="replace")
        return sorted(re.findall(r"(?im)^\s*([\w.-]+\.dll)\s*$", lines))
    if MAC:
        rows = subprocess.check_output(["otool", "-L", exe], text=True).splitlines()
        names = [line.strip().split(" (compatibility version ",1)[0] for line in rows[1:] if line.strip()]
        if exe.suffix == ".dylib":
            # otool -L lists the library's own LC_ID_DYLIB before its imports.
            # Remove only that exact entry, not other Rutis dependencies.
            identity = subprocess.check_output(["otool", "-D", exe], text=True).splitlines()
            assert len(identity)==2 and names and names[0]==identity[1].strip(), (identity,names)
            names.pop(0)
        return sorted(names)
    if not WIN:
        rows = subprocess.check_output(["ldd", exe], text=True, errors="replace").splitlines()
        return sorted(line.split()[0] for line in rows if line.strip())
    return []


def loaded_modules(process):
    if not MAC:
        return sorted({Path(m.path).name.lower() for m in process.memory_maps() if not m.path.startswith("[")})
    # psutil does not implement memory_maps on macOS. Keep the evidence
    # outstanding if the runner lacks permission to inspect its own child.
    if not shutil.which("vmmap"):
        return []
    result = subprocess.run(["vmmap", "-wide", str(process.pid)], stdout=subprocess.PIPE,
                            text=True, errors="replace", timeout=15)
    if result.returncode:
        return []
    return sorted({Path(line[line.index("/"):].strip()).name.lower()
                   for line in result.stdout.splitlines() if "__TEXT" in line and "/" in line})


@contextmanager
def service(exe, app, env):
    with subprocess.Popen([exe,"run","--stdio"], cwd=app, env=env, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, text=True, encoding="utf8") as p:
        timer = threading.Timer(180,p.kill)
        timer.start()
        try:
            reply = receive(p)
            assert reply["ok"], reply
            yield p, reply["value"]
            request(p,"shutdown")
            assert p.wait(20) == 0
        finally:
            timer.cancel()
            if p.poll() is None:
                p.kill()
                p.wait()


def exercise(sdk, app, rust):
    env = env_for(sdk)
    exe = sdk/"bin"/("rutis-host.exe" if WIN else "rutis-host")
    lib = sdk/("bin" if WIN else "lib")/("rutis_ffi.dll" if WIN else "librutis_ffi.dylib" if MAC else "librutis_ffi.so")
    report = {p.name: {"sha256": digest(p), "dependencies": dependencies(p)} for p in (exe, lib)}
    for binary, fields in report.items():
        assert fields["dependencies"], f"provide a dependency reader for {binary}"
        assert not any(Path(dep).name.lower().startswith(("librutis","rutis_ffi","rutis.dll"))
                       for dep in fields["dependencies"]), fields
    report["system"] = {"os":sys.platform, "arch":platform.machine(), "libc":list(platform.libc_ver())}
    report["version"] = subprocess.check_output([exe,"--version"], cwd=app, env=env, text=True).strip()
    assert "(C++, protocol 5)" in report["version"], report
    report["rust_plugin"] = digest(rust)
    program = app / rust.name
    shutil.copy2(rust,program)
    py = app / "reader.py"
    py.write_text(PLUGIN,encoding="utf8")
    js = app / "math.mjs"
    js.write_text(SERVICE.replace("SDK", (sdk/"share/rutis/bindings/node/rutis/src/index.mjs").as_uri()),encoding="utf8")
    config = {"format":1, "id":"consumer",
              "runtimes":{"rust":{"binaries":["./"+program.name]}, "py":{"python":sys.executable}, "node":{}},
              "rows":[{"id":"weather","name":"rust:weather"},{"id":"math","name":"./math.mjs"},
                      {"id":"answer","name":"py:reader"}]}
    (app/"rutis.json").write_text(json.dumps(config),encoding="utf8")
    def check(p, n):
        got = request(p,"call",target="answer.get")
        assert got == ["rust",n], got
    with service(exe,app,env) as (p,first):
        check(p,42)
        root = psutil.Process(p.pid)
        children = root.children(recursive=True)
        loaded = loaded_modules(root)
        names = Counter(c.name() for c in children)
        assert set(first["runtimes"].values()) <= {c.pid for c in children}, names
        assert len(first["runtimes"]) == 3, first
        assert not any(Path(n).stem.lower() in {"cargo","rustc","rutis-host","rustup"} for n in names), names
        assert not any(n.startswith(("librutis","rutis_ffi","rutis.dll")) for n in loaded), loaded
        report["host"] = {"children": dict(names), "loaded": loaded or None}
        py.write_text(PLUGIN.replace("41","42"),encoding="utf8")
        updated = request(p,"reload",refresh=["answer"])
        check(p,43)
        js.write_text("invalid syntax!",encoding="utf8")
        error = request(p,"reload",refresh=["math"],ok=False)
        assert "math" in error, error
        check(p,43)
        js.write_text(SERVICE.replace("SDK",(sdk/"share/rutis/bindings/node/rutis/src/index.mjs").as_uri())
                      .replace("n + 1","n + 2"),encoding="utf8")
        renewed = request(p,"reload",refresh=["math"])
        check(p,44)
        for state in (updated,renewed):
            assert state["rows"]["weather"] == first["rows"]["weather"]
            assert state["runtimes"]["rust-weather"] == first["runtimes"]["rust-weather"]
        children.extend(root.children(recursive=True))
    assert not psutil.wait_procs(children, timeout=10)[1]
    with service(exe,app,env) as (p,_):
        check(p,44)
    print("PASS Python -> Rust + Node 42 -> 43 -> rejected -> 44 -> cold 44", flush=True)
    # The application imports only the installed Python package and names
    # the new C ABI library explicitly. Run the original callbacks twice.
    bindings = Path(__file__).resolve().parents[1]/"ffi/tests/matrix.py"
    watchdog = 240 * max(1, int(env.get("RUTIS_TEST_TIME_SCALE", "1")))
    subprocess.run([sys.executable,"-B",bindings,sdk,"python"], cwd=app, env=env, check=True, timeout=watchdog)
    report.update(values=[42,43,43,44,44], rust_tools_on_path=False, rust_plugin_restarted=False,
                  embedding_cycles=2, no_children=True)
    return report


def main():
    if not __debug__:
        raise SystemExit("enable assertions")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stage", type=Path)
    parser.add_argument("--rust", type=Path, required=True)
    parser.add_argument("--node-deps", type=Path, help="installed node_modules for the pinned Node runtime")
    parser.add_argument("--report", type=Path)
    args = parser.parse_args()
    if args.report:
        args.report.write_text('{"state":"incomplete"}\n',encoding="utf8")
    with tempfile.TemporaryDirectory(prefix="rutis consumer ") as root:
        base = Path(root).resolve()
        app = base / "app"
        app.mkdir()
        marker = app / "owner"
        marker.write_bytes(b"leave user data alone")
        with tempfile.TemporaryDirectory(prefix="install ",dir=base) as dest:
            sdk = Path(dest)/"rutis"
            shutil.copytree(args.stage.resolve(strict=True), sdk)
            modules = sdk/"share/rutis/bindings/node/rutis-runtime/node_modules"
            if not modules.is_dir() and args.node_deps:
                shutil.copytree(args.node_deps.resolve(strict=True),modules)
            if not (modules/"tsx").is_dir():
                raise SystemExit("stage the pinned Node dependencies or pass --node-deps")
            evidence = exercise(sdk, app, args.rust.resolve(strict=True))
        assert not sdk.exists() and marker.read_bytes() == b"leave user data alone"
        evidence.update(removed=True,state="complete")
        if args.report:
            args.report.write_text(json.dumps(evidence,indent=2)+"\n",encoding="utf8")
        print("PASS installed Python embedding and removal, project data intact")


if __name__ == "__main__":
    main()
