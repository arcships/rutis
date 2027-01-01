"""Open and retire two real process-backed levels while another copy stays live."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import sys
import tempfile
import time
from framework import running, gone
from host import HOST, request

SOURCE = """from rutis import define_plugin
import os
def apply(ctx,config):
    class S:
        def read(self): return [config,os.getpid()]
    ctx.provide("title",S())
    ctx.on("sample", lambda: config)
    def cleaned():
        with open("released","a") as out: print(config,file=out)
    ctx.effect(cleaned)
plugin=define_plugin(apply,provides={"title":{"read":"sync"}})
"""
INNER = """from rutis import define_plugin
import os
def apply(ctx,config):
    parent=ctx.use("title")
    class R:
        async def read(self): return [config,parent.read(),os.getpid()]
    ctx.provide("inner",R())
    ctx.on("sample", lambda: config)
    def cleaned():
        with open("released","a") as out: print(config,file=out)
    ctx.effect(cleaned)
plugin=define_plugin(apply,inject=["title"],provides={"inner":{"read":"async"}})
"""

def handles(pid):
    if os.name=="nt":
        import ctypes as c
        k=c.WinDLL("kernel32",use_last_error=True)
        k.OpenProcess.restype=c.c_void_p
        h=c.c_void_p(k.OpenProcess(0x1000,False,pid))
        n=c.c_ulong()
        try:
            assert h and k.GetProcessHandleCount(h,c.byref(n))
            return n.value
        finally:
            if h: k.CloseHandle(h)
    if sys.platform=="darwin":
        try:
            import psutil
        except ImportError:
            return None  # Optional for the short local smoke test.
        return psutil.Process(pid).num_fds()
    folder=Path("/proc")/str(pid)/"fd"
    return len(list(folder.iterdir())) if folder.is_dir() else None

def test(folder,rounds):
    (folder/"source.py").write_text(SOURCE)
    (folder/"inner.py").write_text(INNER)
    value={"__jsExpr":"with.title"}
    rows=[dict(id="group",group=True,instanced=True,config=[
        dict(id="source",name="py:source",config=value),
        dict(id="child",group=True,instanced=True,config=[dict(id="reader",name="py:inner",config=value)])])]
    (folder/"rutis.json").write_text(json.dumps({"rows":rows,"runtimes":{"py":{"python":sys.executable}}}))
    clock=time.monotonic()
    with running(folder) as (p,_):
        def edit(method,*args):
            return request(p,"call",target="rutis/loader."+method,args=args)
        def read(scope,service):
            return request(p,"call",instance=scope,service=service,method="read")
        edit("create_instance","group","b",{"title":"B"})
        sibling=read("b","title")
        assert sibling[0]=="B"
        history=[]
        for i in range(rounds):
            edit("create_instance","group","a",{"title":"A"})
            edit("create_instance","child","i","a",{"title":"I"})
            child,parent,pid=read("i","inner")
            assert child=="I" and parent[0]=="A" and sibling[1]!=pid and pid!=parent[1]
            if i%2: edit("close_instance","i")
            edit("close_instance","a")
            gone(parent[1])
            gone(pid)
            assert read("b","title")==sibling
            live=request(p,"inspect")
            assert live["instances"]==["b"] and len(live["rows"])==len(live["runtimes"])==1,live
            stats=live["resources"]
            if i==0: baseline=stats
            assert stats==baseline,(i,stats,baseline)
            if i in (0,1,9,49) or (i+1)%100==0 or i==rounds-1:
                n=handles(p.pid)
                if n is not None: history.append(n)
                print(json.dumps(dict(round=i+1,handles=n,seconds=round(time.monotonic()-clock,2),
                                      resources=stats if i in (0,rounds-1) else None)),flush=True)
        if history: assert max(history)-min(history)<16,history
        edit("close_instance","b")
        gone(sibling[1])
        final=request(p,"inspect")["resources"]
        for field in ("leases","slots","sessions","wire_rows","wire_calls","wire_pending","listeners","references","waits"):
            assert final[field]==0,(field,final)
    cleaned=(folder/"released").read_text().splitlines()
    assert cleaned.count("A")==cleaned.count("I")==rounds and cleaned.count("B")==1
    print("PASS session-soak",rounds,"releases",len(cleaned),flush=True)
    return dict(state="complete", rounds=rounds, releases=len(cleaned), handles=history,
                host_exe=hashlib.sha256(HOST.read_bytes()).hexdigest(),
                baseline=baseline, final=final, seconds=round(time.monotonic()-clock,2))

if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("host")
    parser.add_argument("rounds", type=int, nargs="?", default=3)
    parser.add_argument("--report",type=Path)
    args=parser.parse_args()
    if not __debug__ or args.rounds < 1:
        parser.error("enable assertions and choose at least one round")
    if args.report:
        args.report.write_text('{"state":"incomplete"}\n',encoding="utf8")
    with tempfile.TemporaryDirectory(prefix="rutis session soak ") as tmp:
        result=test(Path(tmp),args.rounds)
    if args.report:
        args.report.write_text(json.dumps(result,indent=2)+"\n",encoding="utf8")
