"""Deliver Unix TERM through the shipped Node launcher and a private process group."""
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess as sp
import sys
import tempfile
import time

from host import ENV, HOST, ROOT

PLUGIN = """
import asyncio
import os
from pathlib import Path
from rutis import define_plugin

def apply(ctx, config):
    assert "RUTIS_LAUNCHER_TERM_FD" not in os.environ
    async def close():
        with open("cleanup", "a") as log:
            print("once", file=log)
        while not Path("release").exists():
            await asyncio.sleep(.01)
    ctx.effect(close)
    Path("ready.tmp").write_text(str(os.getppid()))
    Path("ready.tmp").replace("ready")
plugin = define_plugin(apply)
"""
# npm moves the launcher out of the group and forwards group TERM to its
# PID. Model only that parent, using the actual JS launcher and native shim.
PARENT = """
import os, signal, subprocess as sp, sys
from pathlib import Path
child = sp.Popen(sys.argv[1:], env=dict(os.environ, npm_command='exec', npm_lifecycle_event='exec'))
Path('launcher').write_text(str(child.pid))
signal.signal(signal.SIGTERM, lambda *_: child.send_signal(signal.SIGTERM))
sys.exit(child.wait())
"""


def setup(root):
    node = shutil.which("node")
    platform = sp.check_output([node, "-p", "process.platform+'-'+process.arch"], text=True).strip()
    folder = root/"node_modules"/"@arcships"/("rutis-host-" + platform)/"bin"
    folder.mkdir(parents=True)
    (folder/"rutis-host").symlink_to(HOST)
    src = ROOT/"node/rutis-host"
    launcher = root/"rutis-host.mjs"
    shutil.copy2(src/"bin/rutis-host.mjs", launcher)
    sp.run(["sh", src/"scripts/build-signal-group.sh", folder/"npm-signal-group.node"],
           cwd=root, check=True, timeout=60)
    return [node, launcher]


def scenario(root, cmd, name, mode, first, second=None, npm=False):
    work = root/name
    work.mkdir()
    (work/"plugin.py").write_text(PLUGIN)
    (work/"rutis.json").write_text(json.dumps({
        "runtimes":{"py":{"python":sys.executable}}, "rows":[{"id":"counter","name":"py:plugin"}]}))
    env = {k:v for k,v in ENV.items() if k.lower() not in ("npm_command", "npm_lifecycle_event")}
    if npm:
        cmd = [sys.executable, "-B", "-c", PARENT, *cmd]
    with (work/"errors").open("wb") as errors, sp.Popen(
            [*cmd, mode, "--stdio", "--shutdown-timeout", "12"], cwd=work, env=env, stdin=sp.PIPE,
            stdout=sp.DEVNULL, stderr=errors, start_new_session=True) as app:
        def stderr():
            return (work/"errors").read_text(errors="replace")
        def wait(file):
            end = time.monotonic() + 25
            while not (work/file).exists():
                assert app.poll() is None and time.monotonic() < end, (name, file, stderr())
                time.sleep(.01)
            return (work/file).read_text()
        try:
            assert os.getpgid(app.pid) == app.pid
            host = int(wait("ready"))
            launcher = int(wait("launcher")) if npm else app.pid
            assert os.getpgid(host) == app.pid
            def send(target):
                if target == "group":
                    os.killpg(app.pid, signal.SIGTERM)
                else:
                    os.kill(host if target == "host" else launcher, signal.SIGTERM)
            send(first)
            wait("cleanup")
            if second:
                send(second)
            else:
                (work/"release").touch()
            assert app.wait(timeout=15) == (2 if second else 0), (name, stderr())
            text = stderr()
            assert text.count("SIGTERM: stopping") == 1, (name, text)
            assert ("SIGTERM: cleanups did not finish" in text) == bool(second), (name, text)
            assert (work/"cleanup").read_text() == "once\n"
            print("PASS launcher", name, flush=True)
        finally:
            if app.poll() is None:
                os.killpg(app.pid, signal.SIGKILL)
                app.wait(timeout=6)


def main():
    assert os.name == "posix" and __debug__
    with tempfile.TemporaryDirectory(prefix="rutis launcher ") as tmp:
        root = Path(tmp)
        cmd = setup(root)
        p = sp.run([HOST, "run"], cwd=root, env=dict(ENV, RUTIS_LAUNCHER_TERM_FD="1"),
                   capture_output=True, text=True, timeout=10)
        assert p.returncode == 1 and p.stderr == "rutis-host: invalid launcher descriptor\n", p
        for mode in ("run", "dev"):
            scenario(root, cmd, mode+"-pid", mode, "launcher")
            scenario(root, cmd, mode+"-group", mode, "group")
        scenario(root, cmd, "npm-group", "run", "group", npm=True)
        for a,b in (("host","launcher"), ("launcher","host"), ("group","group"),
                    ("launcher","launcher"), ("group","launcher"), ("launcher","group")):
            scenario(root, cmd, a+"-then-"+b, "run", a, b)


if __name__ == "__main__":
    main()
