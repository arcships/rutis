"""Exercise the same candidate through archives, pip and the npm launcher, offline."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile
import venv
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import package_runtime as pkg
from native_probe import project

PLUGIN = """
from rutis import define_plugin

def apply(ctx, config):
    class Example:
        def read(self):
            return 42
    ctx.provide("counter", Example())

plugin = define_plugin(apply, provides={"counter":{"read":"sync"}})
"""


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run(stage, artifacts, wheels, work, profile=None):
    expected = pkg.package(stage, artifacts, profile)
    target = expected["target"]
    for file, sha in expected["files"].items():
        assert digest(artifacts/file) == sha
    # Never ship a full SDK when asked for a runtime, or accidentally
    # include override files, adjacent projects or developer dependencies.
    wrong = work/"unexpected"
    shutil.copytree(stage,wrong)
    (wrong/"secrets.txt").touch()
    try:
        pkg.inputs(wrong)
    except ValueError as exc:
        assert "secrets.txt" in str(exc)
    else:
        raise AssertionError("unrecognized files shipped")
    (wrong/"secrets.txt").unlink()
    (wrong/"bin"/pkg.WORKER).unlink()
    try:
        pkg.package(wrong,work/"missing",profile)
    except ValueError as exc:
        assert "requires the bundled rutis-ftlc" in str(exc)
    else:
        raise AssertionError("packaged a host without its compiler")
    app = work/"project"
    app.mkdir()
    (app/"plugin.py").write_text(PLUGIN)
    data = app/"user-data"
    data.write_bytes(b"preserve")
    location = work/"env"
    venv.EnvBuilder(with_pip=False).create(location)
    bin_dir = location / ("Scripts" if pkg.WINDOWS else "bin")
    python = bin_dir / ("python.exe" if pkg.WINDOWS else "python")
    (app/"rutis.json").write_text(json.dumps({"runtimes":{"py":{"python":str(python)}},
        "rows":[{"id":"counter","name":"py:plugin"}]}))
    config = project(work/"native")
    old = {p.name:digest(p) for p in app.iterdir()}
    env = {k:v for k,v in os.environ.items() if k.upper() in
           ("PATH","SYSTEMROOT","SYSTEMDRIVE","TEMP","TMP","TMPDIR","PATHEXT","COMSPEC",
            "WINDIR","HOME","LANG","LC_ALL","USERPROFILE","LOCALAPPDATA","APPDATA")}
    # The stage itself and a second OpenSSL SDK must not mask missing DLLs.
    paths = [p for p in env["PATH"].split(os.pathsep) if p and not any(
        (Path(p)/(tool+(".exe" if pkg.WINDOWS else ""))).exists()
        for tool in ("rustc","cargo","rutis-host"))]
    if pkg.WINDOWS:
        paths = [p for p in paths if not list(Path(p).glob("libssl*.dll"))]
    env.update(RUTIS_CXX=str(work/"missing-compiler"),PATH=os.pathsep.join(paths), PYTHONDONTWRITEBYTECODE="1", PYTHONNOUSERSITE="1",
               npm_config_cache=str(work/"npm-cache"), npm_config_offline="true",
               PIP_NO_INDEX="1", PIP_DISABLE_PIP_VERSION_CHECK="1")
    assert all(not shutil.which(n, path=env["PATH"]) for n in ("rustc","cargo","rutis-host"))

    def execute(*cmd):
        p = subprocess.run(cmd,cwd=app,env=env,capture_output=True,text=True,errors="replace",timeout=120)
        if p.returncode:
            raise RuntimeError((cmd,p.returncode,p.stdout,p.stderr))
        return p.stdout.strip()

    def prove(path, *command):
        assert digest(path) == expected["host"]
        worker=path.with_name(pkg.WORKER)
        assert digest(worker) == expected["compiler"]["sha256"]
        assert execute(worker,"--version").startswith("ftlc "+pkg.FTLC+" ")
        assert execute(*(command or (path,)), "invoke","counter.next","[]",config) == "1"
        assert execute(*(command or (path,)), "invoke","counter.read","[]","rutis.json") == "42"
        source=config.parent/"counter/plugin.cpp"
        original=source.read_bytes()
        try:
            source.write_bytes(original+b'\nvoid invalid(rutis::Module& ctx){ctx.number(ctx.string("bad"));}\n')
            bad=subprocess.run([*(command or (path,)), "invoke","counter.next","[]",config],
                               cwd=app,env=env,text=True,errors="replace",capture_output=True,timeout=60)
            assert bad.returncode and "compile-error" in bad.stderr,bad
        finally:
            source.write_bytes(original)

    # No global install, Cargo or dependency lookup outside the local wheel directory.
    [wheel] = [artifacts/n for n in expected["files"] if n.endswith(".whl")]
    [sdk] = list(wheels.glob("rutis-*-py3-none-any.whl"))
    pip = [sys.executable,"-B","-m","pip","--python",python,"--no-cache-dir"]
    execute(*pip,"install","--no-index","--find-links",wheels,wheel)
    execute(*pip,"check")
    prove(bin_dir/pkg.EXE)
    execute(*pip,"uninstall","-y","rutis-host")
    assert all(not (bin_dir/name).exists() for name in pkg.inputs(stage)[0])
    execute(python,"-B","-c","import rutis")
    print("PASS pip installed the locked SDK, host removed, SDK still usable",flush=True)

    [plain] = [artifacts/n for n in expected["files"] if n.endswith((".tar.gz",".zip"))]
    archive = work/"unpacked"
    if pkg.WINDOWS:
        with zipfile.ZipFile(plain) as z:
            z.extractall(archive)
    else:
        with tarfile.open(plain) as tar:
            tar.extractall(archive,filter="data")
    prove(archive/"bin"/pkg.EXE)
    (archive/"bin"/pkg.WORKER).unlink()
    p = subprocess.run([archive/"bin"/pkg.EXE,"invoke","counter.next","[]",config],
                       cwd=app,env=env,text=True,capture_output=True,timeout=30)
    assert p.returncode and "missing bundled rutis-ftlc" in p.stderr,(p.stdout,p.stderr)
    shutil.rmtree(archive)
    print("PASS relocated archive and removed its complete prefix",flush=True)

    js = work/"node"
    js.mkdir()
    (js/"package.json").write_text('{"name":"local-consumer","private":true}')
    flags = [shutil.which("npm",path=env["PATH"]), "--prefix", js, "--offline",
             "--no-fund","--no-audit","--ignore-scripts"]
    cli = "@arcships/rutis-host"
    platform = cli+"-"+target
    execute(*flags, "install", *(artifacts/n for n in expected["files"] if n.endswith(".tgz")))
    installed = js/"node_modules"
    prove(installed/platform/"bin"/pkg.EXE,"node",installed/cli/"bin/rutis-host.mjs")
    execute(*flags, "uninstall", cli, platform)
    assert not (installed/cli).exists() and not (installed/platform).exists()
    # Exercise the local candidate numbering and each package manager's upgrade
    # path with the identical tested image. Neither rehearsal can publish.
    rejected = work/"rejected"
    try:
        pkg.package(stage,rejected,profile,rc=1,expected_host="0"*64)
    except ValueError as exc:
        assert "tested host" in str(exc) and not rejected.exists()
    else:
        raise AssertionError("untested release was staged")
    versions = []
    for number in (1,2):
        folder = work/f"rc-{number}"
        draft = pkg.package(stage,folder,profile,rc=number,expected_host=expected["host"])
        assert draft["host"] == expected["host"]
        wheel, = folder.glob("*.whl")
        execute(*pip,"install","--no-index",wheel)
        execute(*pip,"check")
        pip_version = execute(python,"-c","from importlib.metadata import version; print(version('rutis-host'))")
        assert pip_version.endswith(f"rc{number}+cpp")
        prove(bin_dir/pkg.EXE)
        execute(*flags, "install", *sorted(folder.glob("*.tgz")))
        meta = json.loads((installed/cli/"package.json").read_bytes())
        assert meta["private"] and meta["version"].endswith(f"-rc.{number}")
        assert meta["dependencies"][platform] == json.loads((installed/platform/"package.json").read_bytes())["version"]
        prove(installed/platform/"bin"/pkg.EXE,"node",installed/cli/"bin/rutis-host.mjs")
        bundle, = folder.glob("*.zip" if pkg.WINDOWS else "*.tar.gz")
        if pkg.WINDOWS:
            with zipfile.ZipFile(bundle) as z:
                z.extractall(archive)
        else:
            with tarfile.open(bundle) as tar:
                tar.extractall(archive,filter="data")
        prove(archive/"bin"/pkg.EXE)
        versions.append(dict(npm=meta["version"],pip=pip_version,archive=bundle.name))
    execute(*flags,"uninstall",cli,platform)
    execute(*pip,"uninstall","-y","rutis-host")
    shutil.rmtree(archive)
    assert not (installed/cli).exists() and not (installed/platform).exists()
    assert all(not (bin_dir/name).exists() for name in pkg.inputs(stage)[0])
    execute(*pip,"uninstall","-y","rutis")
    assert all(digest(app/key)==value for key,value in old.items())
    print("PASS offline npm launcher, native platform package, uninstall, project intact",flush=True)
    return dict(state="complete", **expected, data_intact=True, rust_tools_on_path=False,
                python_sdk={sdk.name:digest(sdk)},rehearsal=versions,rejected_before_pack=True,
                native_calls={"pip":1,"npm":1,"archive":1},missing_compiler_rejected=True,
                checked_rejection=dict(pip=True,npm=True,archive=True),
                calls={"pip":42,"npm":42,"archive":42},removed=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stage", type=Path)
    parser.add_argument("artifacts", type=Path)
    parser.add_argument("--wheels", type=Path, required=True, help="local rutis Python SDK wheels")
    parser.add_argument("--report", type=Path)
    parser.add_argument("--linux-abi", choices=("gnu","musl"))
    args = parser.parse_args()
    if not __debug__:
        parser.error("enable assertions")
    if args.report:
        args.report.parent.mkdir(parents=True,exist_ok=True)
        args.report.write_text('{"state":"incomplete"}\n', encoding="utf8")
    with tempfile.TemporaryDirectory(prefix="rutis local channels ") as tmp:
        result = run(args.stage.resolve(strict=True), args.artifacts.resolve(),
                     args.wheels.resolve(strict=True), Path(tmp),args.linux_abi)
    if args.report:
        args.report.write_text(json.dumps(result,indent=2)+"\n",encoding="utf8")


if __name__ == "__main__":
    main()
