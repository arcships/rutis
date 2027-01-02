"""Exercise the same Dim session through the external Rutis host switch on Linux."""
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import shutil
import signal
import sqlite3
import subprocess as sp
import sys
import tempfile
import time

from build import DIM, revision

HERE = Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parent))
from native_probe import project as native_project

LOCKS = ["Cargo.lock","runtime/package-lock.json","runtime/native-sharing/go.sum",
         "runtime/python-requirements.txt","npm/branch-services.d.ts","npm/plugin.d.ts"]


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def wait_for(child, path, timeout=75):
    end = time.monotonic()+timeout
    while not path.exists():
        if child.poll() is not None or time.monotonic() >= end:
            raise RuntimeError((path.name, child.poll()))
        time.sleep(.05)


def select(root, binary):
    link = root/"next"
    link.symlink_to(binary)
    link.replace(root/"active")


@contextmanager
def serving(root, binary, env):
    select(root,binary)
    with sp.Popen([root/"active","run"],cwd=root,env=env,stdin=sp.DEVNULL,start_new_session=True) as child:
        try:
            end=time.monotonic()+45
            while True:
                if child.poll() is not None:
                    raise RuntimeError(("host startup",child.returncode))
                call=sp.run([root/"active","call","--config",root/"rutis.json","releaseProbe.read",'"ready"'],
                            cwd=root,env=env,capture_output=True,text=True,timeout=15)
                if not call.returncode and json.loads(call.stdout)["phase"]=="ready":
                    break
                if time.monotonic()>end:
                    raise RuntimeError(call.stderr[-500:])
                time.sleep(.2)
            assert Path(f"/proc/{child.pid}/exe").resolve()==binary
            yield child
        finally:
            if child.poll() is None:
                child.send_signal(signal.SIGINT)
                try:
                    child.wait(20)
                except sp.TimeoutExpired:
                    child.kill()
                    child.wait()
                    raise
        assert child.returncode==0,child.returncode


def install_locked(runtime, work, packages, expected, env, *, upgrade):
    """Use a separate copy so npm ci can replace node_modules with the app still running."""
    work.mkdir(exist_ok=True)
    for name in ("package.json", "package-lock.json"):
        shutil.copyfile(runtime/name, work/name)
    lock = work/"package-lock.json"
    original = json.loads(lock.read_bytes())["packages"]
    npm = shutil.which("npm", path=env["PATH"])
    flags = ["--ignore-scripts","--offline","--no-audit","--no-fund"]
    if upgrade:
        sources = sorted(packages.glob("*.tgz"))
        assert len(sources) == 2
        sp.run([npm, "install", *flags, "--package-lock-only", "--save-dev", *sources],
               cwd=work, env=env, check=True, timeout=45)
    fingerprint = digest(lock)
    sp.run([npm, "ci", *flags], cwd=work, env=env, check=True, timeout=45)
    current = json.loads(lock.read_bytes())["packages"]
    assert digest(lock) == fingerprint
    for name in (original.keys() | current.keys()) - {""}:
        if not name.startswith("node_modules/@arcships/rutis-host"):
            assert original[name] == current[name], name
    host = work/"node_modules/@arcships/rutis-host-linux-x64/bin/rutis-host"
    assert digest(host) == digest(expected)
    assert (fingerprint != digest(runtime/"package-lock.json")) == upgrade
    return host, fingerprint


def exercise(dim, binaries, candidate, root):
    runtime=dim/"runtime"
    js=runtime/"node_modules/@arcships"
    previous=(js/"rutis-host-linux-x64/bin/rutis-host").resolve(strict=True)
    assert revision(dim)==DIM and digest(previous)!=digest(candidate)
    assert "0.26.0" in sp.check_output([previous,"--version"],text=True)
    assert "C++" in sp.check_output([candidate,"--version"],text=True)
    for f in ("probe.py","session_plugin.py"):
        shutil.copyfile(HERE/f,root/f)
    shutil.copyfile(runtime/"package.json",root/"package.json")
    (root/"plugins").symlink_to(runtime/"plugins",target_is_directory=True)
    (root/"node_modules").symlink_to(runtime/"node_modules",target_is_directory=True)
    py=Path(os.environ["DIM_TEST_PYTHON"])
    project=root/"rutis.json"
    sharing=binaries/"dim-sharing"
    version=json.loads(sp.check_output([sharing,"--rutis-manifest"]))["plugins"]["dim-terminal-drain"]["version"]
    assert version==DIM,version
    config={"id":"dim","format":1,"runtimes":{"node":{},"go":{"binaries":[str(sharing)]},
            "py":{"python":str(py),"project":str(root)}},"rows":[
            {"id":"ocr","name":"node:./plugins/light-ocr/index.ts"},
            {"id":"drain","name":"go:dim-terminal-drain"},{"id":"probe","name":"py:probe"}]}
    project.write_text(json.dumps(config))
    env=dict(os.environ,DIM_SWITCH_DIR=str(root),RUTIS_NODE_RUNTIME=str(js/"rutis-runtime"),
             DIMCODE_HOME=str(root/"home"),PYTHONDONTWRITEBYTECODE="1",PIP_NO_INDEX="1",npm_config_offline="true")
    env["PATH"]=os.pathsep.join(p for p in env["PATH"].split(os.pathsep) if not any(
        (Path(p)/tool).is_file() for tool in ("cargo","rustc","rustup")))
    assert not any(shutil.which(c,path=env["PATH"]) for c in ("cargo","rustc","rustup"))
    def hashes():
        return {**{name:digest(dim/name) for name in LOCKS},"rutis.json":digest(project),
                "legacy":digest(previous),"candidate":digest(candidate),"go":digest(sharing)}
    before=hashes()
    packages = binaries.parent/"unix/packages"
    work = root/"installed"
    responses={}
    app=sp.Popen([binaries/"transport_flow","--ignored","--exact","foreign_rows::rutis_distribution_switch",
                  "--nocapture"],env=env,cwd=dim/"crates/dim-app-server")
    try:
        def invoke(phase,host):
            (root/("start-"+phase)).touch()
            path=root/("done-"+phase)
            wait_for(app,path)
            result=json.loads(path.read_bytes())
            assert result["phase"]==phase and host.poll() is None
            responses[phase]=result
            assert hashes()==before
            print("PASS Dim session",phase,result["target"],flush=True)

        with serving(root,previous,env) as host:
            invoke("legacy",host)
        try:
            upgraded, new_lock = install_locked(runtime,work,packages,candidate,env,upgrade=True)
            # Use the upgraded npm payload without editing Dim's plugin graph.
            probe = native_project(root/"native-probe")
            assert digest(upgraded.with_name("rutis-ftlc"))==digest(candidate.with_name("rutis-ftlc"))
            assert sp.check_output([upgraded,"invoke","counter.next","[]",probe],
                env=dict(env,RUTIS_CXX="/missing/compiler"),text=True,timeout=45).strip()=="1"
            print("PASS native C++ from the upgraded Dim package",flush=True)
            with serving(root,upgraded,env) as host:
                invoke("candidate",host)
                rejected=root/"bad.json"
                rejected.write_text(json.dumps({**config,"rows":[{"id":"bad","name":"py:missing_dim_candidate"}]}))
                bad=sp.run([upgraded,"check",rejected,"--strict"],cwd=root,env=env,
                           capture_output=True,text=True,timeout=30)
                assert bad.returncode==1 and "missing_dim_candidate" in bad.stdout+bad.stderr, (bad.returncode,bad.stdout,bad.stderr)
                assert host.poll() is None and (root/"active").resolve()==upgraded
        finally:
            select(root,previous)
        restored, old_lock = install_locked(runtime,work,packages,previous,env,upgrade=False)
        select(root,restored)
        for phase in ("rollback","cold"):
            assert (root/"active").resolve()==restored
            with serving(root,restored,env) as host:
                invoke(phase,host)
        assert app.wait(45)==0
    finally:
        if app.poll() is None:
            app.terminate()
            app.wait(15)
    assert len({x["session"] for x in responses.values()})==1 and hashes()==before
    with sqlite3.connect(f"file:{root/'sessions.sqlite'}?mode=ro",uri=True) as db:
        assert db.execute("PRAGMA integrity_check").fetchall()==[("ok",)]
    assert not sp.check_output(["git","status","--porcelain","--untracked-files=no"],cwd=dim)
    return dict(state="complete", dim=DIM, locked=before, rejected_exit=bad.returncode,
                npm_locks=[before["runtime/package-lock.json"],new_lock,old_lock],
                phases=responses, sqlite="ok", source_unchanged=True, rust_tools_on_path=False,
                app_server="Dim Rust", external_host="Rust -> C++ -> Rust -> Rust")


if __name__=="__main__":
    if not __debug__:
        raise SystemExit("enable assertions")
    dim, builds, candidate, output=map(lambda p:Path(p).resolve(),sys.argv[1:])
    with tempfile.TemporaryDirectory(prefix="dim-") as folder:
        report=exercise(dim,builds,candidate,Path(folder))
    output.write_text(json.dumps(report,indent=2)+"\n")
