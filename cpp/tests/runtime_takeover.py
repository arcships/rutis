"""Take the real CPython lease with a second C++ controller while an RPC and cleanup are pending."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

from remote import ENV, TOKEN, dial, running, request, receive, service, project, call, until

PROBE="""
import asyncio
from pathlib import Path
from rutis import define_plugin

def mark(name):
    with open("events","a") as f: print(name, file=f)

def apply(ctx, cfg):
    label=cfg["label"]
    if Path("live").exists(): raise ValueError("two active leases")
    Path("live").write_text(label)
    mark("start "+label)
    class Probe:
        def who(self): return label
        async def wait(self):
            mark("call "+label)
            await asyncio.sleep(30)
    ctx.provide("probe", Probe())
    async def close():
        mark("closing "+label)
        while label=="A" and not Path("allow").exists():
            await asyncio.sleep(.01)
        Path("live").unlink()
        mark("closed "+label)
    ctx.effect(close)
plugin=define_plugin(apply,provides={"probe":{"who":"sync","wait":"async"}})
"""


def wait_for(predicate):
    end=time.monotonic()+10
    while not predicate():
        assert time.monotonic()<end
        time.sleep(.01)


def run(root):
    gpu=project(root,"gpu")
    (gpu/"probe.py").write_text(PROBE)
    def history():
        return (gpu/"events").read_text().splitlines() if (gpu/"events").exists() else []
    device=subprocess.Popen([sys.executable,"-B","-m","rutis","listen:ws://127.0.0.1:0/rutis","--id","gpu","--peer","main",str(gpu)],
                            cwd=gpu,env=dict(ENV,RUTIS_TOKEN=TOKEN),stderr=subprocess.PIPE,text=True)
    try:
        line=device.stderr.readline().strip()
        assert "listening on" in line,line
        address=line.split()[-1]
        if not address.startswith("ws:"): address="ws://"+address+"/rutis"
        def doc(label):
            return {"id":"main","rows":[dial("gpu",address),
                {"id":"row","name":"gpu:probe","config":{"label":label}}]}
        aa=project(root,"A")
        bb=project(root,"B")
        with running(aa,doc("A")) as (a,_):
            service(a,"probe")
            assert call(a,"probe.who")=="A"
            ticket=request(a,"start",target="probe.wait")
            wait_for(lambda:"call A" in history())
            with running(bb,doc("B")) as (b,_):
                wait_for(lambda:"closing A" in history())
                until(a,lambda status:"probe" not in status["services"])
                error=request(a,"result",ticket=ticket,ok=False)
                assert any(x in error for x in ("replaced","disconnected","closed","cancelled","connection","gone")),error
                # Retire the old dial explicitly. A disconnected dial would
                # otherwise reconnect by protocol design.
                (aa/"rutis.json").write_text('{"id":"main","rows":[]}')
                request(a,"reload")
                assert "unknown ticket" in request(a,"result",ticket=ticket,ok=False)
                for _ in range(6):
                    assert "probe" not in request(b,"status")["services"]
                    assert history()==["start A","call A","closing A"],history()
                (gpu/"allow").touch()
                service(b,"probe")
                assert call(b,"probe.who")=="B"
                assert history()==["start A","call A","closing A","closed A","start B"],history()
                for k in ("links","wire_calls","waits","references","held_references","sessions","leases"):
                    assert request(a,"inspect")["resources"][k]==0,k
                (bb/"rutis.json").write_text('{"id":"main","rows":[]}')
                request(b,"reload")
                wait_for(lambda:"closed B" in history())
                assert history()[-2:]==["closing B","closed B"],history()
                (bb/"rutis.json").write_text(json.dumps(doc("C")))
                request(b,"reload")
                service(b,"probe")
                assert call(b,"probe.who")=="C"
            wait_for(lambda:"closed C" in history())
        assert not (gpu/"live").exists()
        assert history().count("start C")==1 and history().count("call A")==1,history()
        print("PASS losing RPC fails once, new controller waits for lease cleanup, detach and redial")
    finally:
        (gpu/"allow").touch()
        if device.poll() is None:
            device.terminate()
            try: device.wait(6)
            except subprocess.TimeoutExpired:
                device.kill()
                device.wait()
        device.stderr.close()


if __name__=="__main__":
    with tempfile.TemporaryDirectory(prefix="rutis lease ") as tmp: run(Path(tmp))
