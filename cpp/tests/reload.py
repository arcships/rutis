"""Exercise disk edits, not synthetic row plans, against one long-lived host."""
import json
import os
from pathlib import Path
import signal
import subprocess as sp
import sys
import tempfile
import time
from contextlib import contextmanager

from host import ROOT, ENV, HOST, request, receive
from signals import Process

PY="""
from rutis import define_plugin
def apply(ctx,cfg):
    class Provider:
        def read(self): return "VERSION"
    ctx.provide("provider",Provider())
    if "VERSION"=="bad": raise ValueError("rejected candidate")
plugin=define_plugin(apply, provides={"provider":{"read":"sync"}})
"""
SCRIPT="""
import {definePlugin} from 'SDK'
export default definePlugin({
  provides:{provider:{read:'sync'}},
  apply(ctx) {
    ctx.provide("provider",{read(){return "VERSION"}})
    if ("VERSION"==="bad") throw new Error("rejected candidate")
  }
})
"""
GO="""
package main
import (
  "fmt"
  "github.com/arcships/rutis/go/rutis"
)
type Provider struct{}
func (*Provider) Read() string {return "VERSION"}
func main() {
  rutis.Serve(rutis.Define(rutis.Plugin[struct{}]{
    Name:"provider",Provides:rutis.Provides{"provider":rutis.MethodsOf[*Provider](rutis.Sync("Read"))},
    Apply:func(ctx *rutis.Ctx,cfg struct{}) error {
      ctx.Provide("provider",&Provider{})
      if "VERSION"=="bad" {return fmt.Errorf("rejected candidate")}
      return nil
    },
  }))
}
"""
READER="""
from rutis import define_plugin
def apply(ctx,cfg):
    provider=ctx.use("provider")
    class Reader:
        def read(self): return [provider.read(),cfg]
    ctx.provide("reader",Reader())
plugin=define_plugin(apply,inject=["provider"],provides={"reader":{"read":"sync"}})
"""
STABLE="""
from rutis import define_plugin
def apply(ctx,cfg):
    def stop():
        with open("retired","a") as f: print("retired",file=f)
    ctx.effect(stop)
    ctx.provide("stable",{"id":lambda:42})
plugin=define_plugin(apply,provides={"stable":{"id":"sync"}})
"""


def wait(p,condition,deadline=18):
    end=time.monotonic()+deadline
    while True:
        state=request(p,"status")
        if condition(state): return state
        assert time.monotonic()<end,state
        time.sleep(.03)


def write(path,data):
    tmp=path.with_suffix(".writing")
    tmp.write_text(json.dumps(data) if isinstance(data,dict) else data)
    tmp.replace(path)


@contextmanager
def live(path,mode,*flags):
    with (path/"stderr.log").open("a") as log:
        child=sp.Popen([HOST,mode,"--stdio","--wait-ready",*flags],cwd=path,env=ENV,
                       stdin=sp.PIPE,stdout=sp.PIPE,stderr=log,text=True,encoding="utf8")
        try:
            status=receive(child)["value"]
            yield child,status
            request(child,"shutdown")
            assert child.wait(16)==0
        except BaseException:
            print((path/"stderr.log").read_text(errors="replace")[-1200:],file=sys.stderr)
            raise
        finally:
            if child.poll() is None: child.kill()
            child.wait()
            child.stdin.close()
            child.stdout.close()


def project(work,lang):
    runtimes={"py":{"python":sys.executable}}
    (work/"stable.py").write_text(STABLE)
    (work/"reader.py").write_text(READER)
    if lang=="py":
        name="py:provider"
        source=work/"provider.py"
        def edit(version):
            write(source,"def incomplete(:" if version=="syntax" else PY.replace("VERSION",version))
    elif lang in ("node","bun"):
        runtime=ROOT/("node/rutis-runtime" if lang=="node" else "bun/rutis-bun")
        runtimes[lang]={"runtime":str(runtime)}
        (work/"package.json").write_text('{"type":"module"}')
        name=("./" if lang=="node" else "bun:./")+"provider.mjs"
        source=work/"provider.mjs"
        def edit(version):
            write(source,"export default syntax +" if version=="syntax" else
                  SCRIPT.replace("SDK",(ROOT/"node/rutis/src/index.mjs").as_uri()).replace("VERSION",version))
    else:
        assert lang=="go"
        name="go:provider"
        source=work/("provider.exe" if os.name=="nt" else "provider")
        runtimes["go"]={"binaries":[str(source)]}
        module=(ROOT/"go/rutis").as_posix()
        (work/"go.mod").write_text('module rutis.local/reload\n\ngo 1.24\nrequire github.com/arcships/rutis/go/rutis v0.0.0\nreplace github.com/arcships/rutis/go/rutis => "'+module+'"\n')
        def edit(version):
            tmp=work/"candidate"
            (work/"main.go").write_text("package main\nfunc broken(" if version=="syntax" else GO.replace("VERSION",version))
            build=sp.run(["go","build","-o",tmp,"."],env=dict(ENV,GOWORK="off",GOPROXY="off"),cwd=work,capture_output=True,text=True,timeout=125)
            if version=="syntax":
                assert build.returncode and not tmp.exists(),build
            else:
                assert build.returncode==0,build.stderr
                tmp.replace(source)
    edit("v1")
    data={"id":"demo","runtimes":runtimes,"rows":[{"id":"provider","name":name},
          {"id":"reader","name":"py:reader","config":1},{"id":"stable","name":"py:stable"}]}
    file=work/"rutis.json"
    write(file,data)
    return file,source,data,edit


def check(work,lang):
    file,source,doc,edit=project(work,lang)
    with live(work,"dev") as (p,before):
        def read(expected): assert request(p,"call",target="reader.read")==expected
        read(["v1",1])
        version=request(p,"inspect")["modules"]["provider"]["version"]
        original=source.read_bytes()
        edit("syntax")
        if lang=="go":
            time.sleep(.8)
            assert source.read_bytes()==original and request(p,"status")==before
        else:
            failure=wait(p,lambda s:"last_reload" in s)
            problem=failure.pop("last_reload")
            assert problem["phase"]=="prepare" and problem["active_versions"]["provider"]==version,problem
            assert failure==before
            read(["v1",1])
            # No automatic hot repair after an import error. Re-reading an
            # unchanged project must not erase the rejected source marker.
            assert request(p,"reload")["last_reload"]==problem
        edit("bad")
        failed=wait(p,lambda s:"rejected candidate" in s.get("last_reload",{}).get("error",""))
        reason=failed.pop("last_reload")
        assert reason["phase"]=="apply" and reason["retained"] and failed==before,(reason,failed)
        assert request(p,"inspect")["modules"]["provider"]["version"]==version
        read(["v1",1])
        assert not (work/"retired").exists()
        edit("v2")
        after=wait(p,lambda s:"last_reload" not in s)
        assert after["rows"]["provider"]["generation"]!=before["rows"]["provider"]["generation"]
        assert after["rows"]["reader"]["generation"]!=before["rows"]["reader"]["generation"]
        assert after["rows"]["stable"]==before["rows"]["stable"] and not (work/"retired").exists()
        read(["v2",1])
        assert json.loads(file.read_text())==doc and source.read_bytes()!=original
    assert (work/"retired").read_text().splitlines()==["retired"]
    with live(work,"run") as (p,before):
        assert request(p,"call",target="reader.read")==["v2",1]
        edit("bad")
        error=request(p,"call",target="rutis/loader.reload",args=["provider"],ok=False)
        failed=request(p,"status")
        problem=failed.pop("last_reload")
        assert "rejected candidate" in error and problem["origin"]=="module" and failed==before,(error,problem,failed)
        assert request(p,"call",target="rutis/loader.status")["last_reload"]==problem
        assert request(p,"call",target="reader.read")==["v2",1]
        edit("v3")
        request(p,"call",target="rutis/loader.reload",args=["provider"])
        assert "last_reload" not in request(p,"status")
        assert request(p,"call",target="reader.read")==["v3",1]
    with live(work,"run") as (p,_):
        assert request(p,"call",target="reader.read")==["v3",1]
    print("PASS",lang,"dev import/build and apply failures, unchanged sibling, dependent restart, module rejection, cold restart",flush=True)


def overlapping_failures(work):
    file,source,doc,edit=project(work,"py")
    reader=work/"reader.py"
    with live(work,"run") as (p,before):
        def reload(name,ok=True):
            return request(p,"call",target="rutis/loader.reload",args=[name],ok=ok)
        edit("bad")
        rejected=source.read_bytes()
        assert "rejected candidate" in reload("provider",False)
        first=request(p,"status")["last_reload"]
        write(reader,"def invalid(:")
        for _ in range(3):
            reload("reader",False)
            report=request(p,"status")
            assert report["rows"]==before["rows"]
            assert report["reload_failures"]==[first,report["last_reload"]],report
            assert report["last_reload"]["refresh"]==["reader"]
            assert request(p,"call",target="rutis/loader.status")["reload_failures"]==report["reload_failures"]
        write(file,"{")
        assert "invalid JSON" in request(p,"reload",ok=False)
        write(reader,READER)
        reload("reader")
        pending=request(p,"status")
        assert pending["last_reload"]["phase"]=="read" and len(pending["reload_failures"])==2,pending
        doc["rows"][0]["config"]={"revision":2}
        write(file,doc)
        restored=request(p,"reload")
        assert restored["last_reload"]==first and "reload_failures" not in restored,restored
        for name in ("reader","provider"):
            assert restored["rows"][name]["generation"]!=before["rows"][name]["generation"]
        assert restored["rows"]["stable"]==before["rows"]["stable"]
        assert source.read_bytes()==rejected and request(p,"call",target="reader.read")==["v1",1]
        edit("v2")
        reload("provider")
        assert "last_reload" not in request(p,"status")
        assert request(p,"call",target="reader.read")==["v2",1]
    print("PASS independent reload diagnostics, dependency restart and unchanged rejected source",flush=True)


def watch(work):
    file,_,doc,_=project(work,"py")
    with live(work,"run","--watch-config") as (p,before):
        pid=before["runtimes"]["py"]
        write(file,"invalid")
        time.sleep(.2)
        assert request(p,"status")==before
        write(file,doc)
        time.sleep(.7)
        assert request(p,"status")==before
        for value,phase,label in [("{","read","invalid JSON"),(dict(doc,id="other"),"policy","id requires restart"),
                (dict(doc,runtimes={"py":dict(doc["runtimes"]["py"],restart="exit")}),"policy","runtimes.py requires restart")]:
            write(file,value)
            rejected=wait(p,lambda s:label in s.get("last_reload",{}).get("error",""))
            assert rejected.pop("last_reload")["phase"]==phase and rejected==before,rejected
        doc["rows"][1]["config"]=2
        changed=time.monotonic()
        write(file,doc)
        after=wait(p,lambda s:"last_reload" not in s)
        assert time.monotonic()-changed>=.48
        assert request(p,"call",target="reader.read")==["v1",2]
        for row in ("provider","stable"): assert after["rows"][row]==before["rows"][row]
        assert after["runtimes"]["py"]==pid and not (work/"retired").exists()
        with Process(pid) as proc:
            write(file,{"id":"demo","rows":[]})
            wait(p,lambda s:not s["runtimes"])
            assert proc.exited(0) and (work/"retired").read_text().splitlines()==["retired"]
    if hasattr(signal,"SIGUSR1"):
        write(file,doc)
        with live(work,"run") as (p,before):
            doc["rows"][1]["config"]=3
            write(file,doc)
            p.send_signal(signal.SIGUSR1)
            wait(p,lambda s:s["rows"]["reader"]!=before["rows"]["reader"])
            assert request(p,"call",target="reader.read")==["v1",3]
    print("PASS stable window, project and runtime restart policy, config repair and removal before success",flush=True)


if __name__=="__main__":
    for language in sys.argv[2:] or ["py"]:
        with tempfile.TemporaryDirectory(prefix="rutis reload ") as tmp: check(Path(tmp),language)
        if language=="py":
            with tempfile.TemporaryDirectory(prefix="rutis failures ") as tmp: overlapping_failures(Path(tmp))
            with tempfile.TemporaryDirectory(prefix="rutis config ") as tmp: watch(Path(tmp))
