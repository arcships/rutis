"""Rust process profile against a real CPython SDK in the C++ host."""
import contextlib
import json
import os
from pathlib import Path
import shutil
import subprocess as sp
import sys
import tempfile
import time
from host import ROOT, HOST, ENV, request, receive

CLOCK = """
from rutis import define_plugin

def apply(ctx,config):
    class Clock:
        def now(self): return 42
        async def invoke(self,fn): return await fn(41)
    ctx.provide("clock", Clock())
    ctx.on("python-event", lambda *args: "python")
plugin=define_plugin(apply, provides={"clock":{"now":"sync","invoke":"async"}})
"""
CONSUMER = """
from rutis import define_plugin
import datetime, decimal, gc, uuid

def apply(ctx,config):
    rust=ctx.use("lab")
    class Object:
        def plus(self,x): return x+1
    class Probe:
        def data(self):
            point=datetime.datetime(2024,3,4,12,30)
            tree=[
                datetime.date(2024,3,4), point.time(), point, point.replace(tzinfo=datetime.timezone.utc),
                uuid.UUID("123e4567-e89b-12d3-a456-426655440000"), decimal.Decimal("12.25"),
                2**80, b"\\x00hello", {1:"number","1":{2,3}},
                {"type":"reference","value":{"home":False,"id":13,"kind":"function"}}
            ]
            assert rust.echo(tree)==tree
            assert rust.numbers()==[98765432101234567890123456789,{1:"number","1":"text"},{"blue","yellow"}]
            return len(tree)
        async def refs(self):
            f=lambda x:x+1
            assert rust.echo(f) is f
            assert rust.callback(f)==42
            obj=Object()
            assert rust.object(obj)==42
            assert rust.echo(obj) is obj
            second=rust.issue()
            assert await second(42)==42
            return 42
        def idle(self):
            gc.collect()
            return rust.plain()
        async def later(self): return await rust.later()
        async def publish(self):
            assert await ctx.serial("vote")=="vote"
            assert ctx.bail("vote")=="vote"
            assert await ctx.waterfall("route", terminal=lambda: "end")=="rust/end"
            await ctx.parallel("rust-event")
            ctx.emit("rust-event")
            return [rust.publish("serial"),rust.publish("bail")]
    ctx.provide("verify", Probe())
plugin=define_plugin(apply,inject=["lab"])
"""


def wait(predicate, label, seconds=8):
    until=time.monotonic()+seconds
    while time.monotonic()<until:
        if predicate(): return
        time.sleep(.015)
    raise AssertionError(label)


def run(host,binary,root):
    folder=root/"rustlab"/"bin"
    folder.mkdir(parents=True)
    exe=folder/("plugin.exe" if os.name=="nt" else "plugin")
    shutil.copy2(binary,exe)
    env=dict(ENV)
    env["PATH"]=os.pathsep.join(path for path in env["PATH"].split(os.pathsep)
        if path and not any(shutil.which(tool,path=path) for tool in ("rustc","cargo","rustup")))
    assert not any(shutil.which(tool,path=env["PATH"]) for tool in ("rustc","cargo","rustup"))
    manifest=json.loads(sp.check_output([exe,"--rutis-manifest"],env=env,timeout=10))
    assert set(manifest["requires"])<=set(manifest["capabilities"])
    assert manifest["plugins"]["rustlab"]["provides"]["lab"]["later"]=="async"
    (root/"clock_plugin.py").write_text(CLOCK,encoding="utf-8")
    (root/"consumer.py").write_text(CONSUMER,encoding="utf-8")
    config=root/"rutis.json"
    clock={"id":"clock","name":"py:clock_plugin"}
    worker={"id":"worker","name":"rust:rustlab"}
    use={"id":"use","name":"py:consumer"}
    (root/"health.py").write_text('''
from rutis import define_plugin
def apply(ctx,config):
    lab=ctx.use("lab")
    class Health:
        def read(self): return lab.plain()
    ctx.provide("health",Health())
plugin=define_plugin(apply,inject=["lab"])
''',encoding="utf-8")
    healthy={"id":"sibling","group":True,"isolate":{"lab":True},"config":[
        {"id":"healthy","name":"rust:rustlab"},{"id":"watch","name":"py:health"}]}
    def rows(*items):
        config.write_text(json.dumps({"runtimes":{"py":{"python":sys.executable}},"rows":list(items)}))
    rows(clock,worker,use,healthy)
    def log(): return (root/"ticks").read_text().splitlines() if (root/"ticks").is_file() else []
    errors=root/"errors"
    with errors.open("wb") as err:
        p=sp.Popen([host,"run","--stdio","--wait-ready"],env=env,cwd=root,
                   stdin=sp.PIPE,stdout=sp.PIPE,stderr=err,text=True,encoding="utf-8")
    def call(method,*args): return request(p,"call",target=method,args=args)
    def counts(): return request(p,"inspect")["resources"]
    try:
        ready=receive(p)
        assert ready["ok"],ready
        rt=ready["value"]["runtimes"]
        assert len(rt)==2,rt
        assert call("lab.plain")==42
        wait(lambda:"retired" in log(),"interval did not retire")
        assert log()==["once","start","end","start","end","start","end","retired"],log()
        assert call("lab.timers")==0
        assert "worker: timer failed: probe failure" in errors.read_text(encoding="utf-8")
        assert call("verify.data")==10
        assert [call("verify.later") for _ in range(2)]==[1,2]
        error=request(p,"call",target="lab.broken",ok=False)
        assert "LabError" in str(error) and "intentional" in str(error),error
        assert call("verify.publish")==["python","python"]
        wait(lambda:log().count("event")==2,"emit or parallel lost")
        base=counts()
        for _ in range(50):
            assert call("verify.refs")==42
            assert call("lab.send")==42
        wait(lambda:call("verify.idle")==42 and counts()["references"]==base["references"],"reference leak")
        assert counts()["waits"]==base["waits"]
        assert request(p,"status")["runtimes"]==rt
        print("PASS Rust typed values, callbacks in both directions, remote object, async, errors and five dispatch modes",flush=True)
        assert call("health.read")==42
        ticket=request(p,"start",target="lab.hang")
        wait(lambda:"in-call" in log(),"async call not started")
        assert call("lab.arm")
        wait(lambda:"in-flight" in log(),"timer not started")
        rows(clock,healthy)
        request(p,"reload")
        wait(lambda:"cleanup" in log(),"cleanup never ran")
        assert log()[-3:]==["in-flight","cancelled","cleanup"],log()
        after=log()
        assert request(p,"status")["rows"]["healthy"]["state"]=="running"
        assert call("health.read")==42
        assert request(p,"status")["runtimes"]==rt
        time.sleep(.35)
        assert log()==after and "cancelled-fired" not in log(),log()
        print("PASS Rust managed timers, self-cancel, retained healthy sibling and unload in flight",flush=True)
        assert request(p,"result",ticket=ticket,ok=False)=="plugin cancelled"
        rows(clock)
        request(p,"reload")
        assert len(request(p,"status")["runtimes"])==1
        assert call("clock.now")==42
        request(p,"shutdown")
        assert p.wait(10)==0
        print("PASS Rust pending future cancelled, remaining CPython session healthy",flush=True)
    except BaseException:
        print(errors.read_text(encoding="utf-8",errors="replace")[-1600:],file=sys.stderr)
        raise
    finally:
        if p.poll() is None:
            with contextlib.suppress(OSError,sp.TimeoutExpired):
                p.communicate('{"op":"shutdown"}\n',timeout=5)
        if p.poll() is None: p.kill()
        p.wait()
        p.stdin.close()
        p.stdout.close()


if __name__=="__main__":
    if not __debug__: raise SystemExit("run with assertions enabled")
    with tempfile.TemporaryDirectory(prefix="rutis Rust profile ") as tmp:
        run(HOST,Path(sys.argv[2]).resolve(),Path(tmp))
