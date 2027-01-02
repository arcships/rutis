"""Black-box host promises. Only processes created in this test are signalled."""
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from contextlib import contextmanager

from host import ENV, HOST, ROOT, receive, request


def registry():
    source = ROOT / "docs/guarantees.json"
    if not source.exists():
        print("SKIP registry outside full checkout")
        return
    book = json.loads(source.read_bytes())
    promises = book["core"] + book["sdk"]
    original = (ROOT / "docs/guarantees.en.md").read_text(encoding="utf8")
    expected = re.findall(r"^\| `([^`]+)` \|", original, re.M)
    assert expected == [entry["id"] for entry in promises] and len(expected) == len(set(expected))
    for language in ["", ".en"]:
        path = ROOT / "cpp/bench" / f"guarantees{language}.md"
        lines = [s for s in path.read_text(encoding="utf8").splitlines() if s.startswith("| `")]
        for line, entry in zip(lines, promises, strict=True):
            _, key, _, links, _, _ = line.split("|")
            assert key.strip(" `") == entry["id"]
            names = []
            for name, target in re.findall(r"\[([^\]]+)\]\(([^)]+)\)", links):
                resolved = (path.parent / target).resolve(strict=True)
                assert resolved == (ROOT / book["suites"][name]["source"]).resolve()
                names.append(name)
            assert names == entry["tests"]
    print(f"{len(expected)} registry entries mapped including SDK timers, node links and remote leases")


# guarantee: events/mode-catalog, core/D32, core/D22
def strict(w):
    for source in (ROOT/"cpp/examples/local").glob("*.py"):
        shutil.copy2(source, w/source.name)
    plugin={"id":"greeter","name":"py:greeter","config":{"greeting":"Hello"}}
    data={"format":1,"runtimes":{"py":{"python":sys.executable}},"rows":[plugin]}
    samples=[
      ("valid local",data,0),
      ("simple group",dict(data,rows=[dict(id='g',group=True,config=[plugin])]),0),
      ("wrong plugin config",dict(data,rows=[dict(plugin,config={"greeting":3})]),1),
      ("missing provider",dict(data,rows=[{"id":"welcome","name":"py:welcome"}]),1),
      ("format 99",dict(format=99,rows=[]),1),
      ("row field typo",dict(data,rows=[dict(plugin,disabeld=True)]),1),
      ("unknown event mode",dict(rows=[],events={"x":{"mode":"emti"}}),1),
      ("unknown event policy",dict(rows=[],events={"x":{"mode":"bail","on_mismatch":"ignore"}}),1),
      ("reserved event",dict(rows=[],events={"rutis/row":{"mode":"bail"}}),1),
      ("observability metrics",dict(rows=[],observability={"mode":"metrics"}),0),
      ("listen empty list",dict(rows=[],listen=[]),0),
      ("valid empty group",dict(rows=[{"id":"g","group":True,"config":[]}]),0),
      ("instanced group",dict(rows=[{"id":"g","group":True,"instanced":True,"config":[]}]),0),
      ("valid events",dict(rows=[],events={"x":{"mode":"waterfall","on_mismatch":"error"}}),0),
    ]
    for label, settings, expected in samples:
        (w/"rutis.json").write_text(json.dumps(settings))
        p = subprocess.run([HOST,"check","rutis.json","--strict"], cwd=w, env=ENV,
                           capture_output=True, text=True, timeout=12)
        assert expected == p.returncode, (label,p.stderr)
    print(len(samples), "strict configuration checks")
    (w/"rutis.json").unlink()
    (w/"pyproject.toml").write_text('[project]\nname="greeter"\nversion="0.1.0"\n')
    with running(w, "dev") as (p, status):
        assert "greeter" in status["rows"]
        assert request(p,"call",target="greeter.hello",args=["Ada"]) == "Hello, Ada!"


@contextmanager
def running(w, mode="run", *flags):
    group = subprocess.CREATE_NEW_PROCESS_GROUP if os.name=="nt" else 0
    with subprocess.Popen([HOST,mode,"." if mode=="dev" else "rutis.json","--stdio",*flags],
                          cwd=w, env=ENV, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          text=True, creationflags=group) as p:
        try:
            yield p, receive(p)["value"]
            if p.poll() is None:
                request(p,"shutdown")
                assert p.wait(timeout=8)==0
        finally:
            if p.poll() is None:
                p.kill()
                p.wait()


def gone(pid):
    if os.name=="nt":
        import ctypes
        k=ctypes.WinDLL("kernel32",use_last_error=True)
        k.OpenProcess.restype=ctypes.c_void_p
        handle=k.OpenProcess(0x100000,False,pid)
        if not handle:
            assert ctypes.get_last_error()==87
            return
        try:
            assert k.WaitForSingleObject(ctypes.c_void_p(handle),8000)==0, pid
        finally:
            k.CloseHandle(ctypes.c_void_p(handle))
    else:
        for _ in range(80):
            try:
                os.kill(pid,0)
            except ProcessLookupError:
                return
            time.sleep(.1)
        raise AssertionError(f"runtime still alive {pid}")


PLUGIN = """from rutis import define_plugin
import time, os
from pathlib import Path
def apply(ctx, config):
    class API:
        def pid(self): return os.getpid()
        def value(self): return 123
        def large(self): return 'a' * (16*1024*1024+1)
    ctx.provide('probe', API())
    def end():
        if config: time.sleep(float(config))
        with Path('ends').open('a') as f: print(os.getpid(),file=f)
    ctx.effect(end)
plugin=define_plugin(apply,provides={'probe':{'pid':'sync','value':'sync','large':'sync'}})
"""


# guarantee: bridge/spawned-processes-own-channel, host/killed-host-leaves-no-runtimes,
# host/stop-on-signal, host/reload-config, host/dev-failed-reload-keeps-old
def processes(w):
    file=w/"rutis.json"
    source=w/"probe.py"
    source.write_text(PLUGIN)
    data={"runtimes":{"py":{"python":sys.executable}},"rows":[{"id":"probe","name":"py:probe"}]}
    file.write_text(json.dumps(data))
    with running(w) as (a, initial), running(w) as (b, second):
        first, other=initial["runtimes"]["py"],second["runtimes"]["py"]
        assert first!=other
        assert request(a,"call",target="probe.pid")==first
        assert request(b,"call",target="probe.pid")==other
        a.kill()
        a.wait()
        gone(first)
        assert request(b,"call",target="probe.pid")==other
        for change in [dict(id="another"),dict(runtimes={**data["runtimes"],"go":{"binaries":[]}}),
                       dict(runtimes={"py":{"restart":"exit"}}),dict(format=100)]:
            file.write_text(json.dumps({**data,**change}))
            request(b,"reload",ok=False)
            retained=request(b,"status")
            assert retained.pop("last_reload")["retained"] and retained==second
        file.write_text(json.dumps(data))
        assert request(b,"call",target="probe.pid")==other
    gone(other)
    assert str(other) in (w/"ends").read_text().splitlines()
    with running(w,"dev") as (p, initial):
        source.write_text("syntax error here")
        request(p,"reload",refresh=["probe"],ok=False)
        retained=request(p,"status")
        diagnostic=retained.pop("last_reload")
        assert diagnostic["kind"]=="ApplyFailed" and diagnostic["refresh"]==["probe"] and retained==initial
        assert request(p,"call",target="probe.value")==123
        source.write_text(PLUGIN.replace("return 123","return 456"))
        request(p,"reload",refresh=["probe"])
        assert request(p,"call",target="probe.value")==456
        assert "last_reload" not in request(p,"status")
    data["rows"][0]["config"]=1.0
    file.write_text(json.dumps(data))
    with running(w,"run","--shutdown-timeout=0.15") as (p, initial):
        request(p,"shutdown")
        assert p.wait(timeout=4)==2
        gone(initial["runtimes"]["py"])
    for bad in ["0","-1","nan","infinity","xyz"]:
        p=subprocess.run([HOST,"run","--shutdown-timeout",bad],cwd=w,capture_output=True,timeout=5)
        assert p.returncode==1 and b"shutdown-timeout" in p.stderr
    data["rows"][0]["config"]=None
    file.write_text(json.dumps(data))
    with running(w) as (p, initial):
        pid=initial["runtimes"]["py"]
        p.send_signal(signal.CTRL_BREAK_EVENT if os.name=="nt" else signal.SIGTERM)
        assert p.wait(timeout=6)==0, hex(p.returncode)
        gone(pid)
        assert (w/"ends").read_text().splitlines().count(str(pid))==1


if __name__=="__main__":
    registry()
    for check in [strict, processes]:
        with tempfile.TemporaryDirectory(prefix="rutis contracts ") as tmp:
            check(Path(tmp))
        print("PASS",check.__name__,flush=True)
