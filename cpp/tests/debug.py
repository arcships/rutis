"""Hit real breakpoints and resume the application. Test ports bind to loopback."""
import concurrent.futures
from contextlib import contextmanager
import json
import os
from pathlib import Path
import re
import signal
import socket
import subprocess as sp
import sys
import tempfile
import time

from host import ROOT, ENV, HOST, receive, request
from reload import write
from signals import Process

PY='''
import os
from rutis import define_plugin
def apply(ctx,cfg):
    assert os.environ["RUTIS_DEBUG"]=="1"
    class Service:
        def answer(self):
            score=cfg["base"]
            breakpoint()
            return score+1
        def value(self): return cfg["base"]+1
        def pid(self): return os.getpid()
    ctx.provide("probe",Service())
plugin=define_plugin(apply,provides={"probe":{"answer":"sync","value":"sync","pid":"sync"}})
'''
JS='''
import {definePlugin} from 'SDK'
export default definePlugin({
  provides:{probe:{answer:"sync",value:"sync"}},
  apply(ctx,cfg) {
    if (process.env.RUTIS_DEBUG!=="1") throw Error("missing debug flag")
    ctx.provide("probe",{
      answer(){
        const score=cfg.base
        debugger
        return score+1
      },
      value(){return cfg.base+1}
    })
  }
})
'''
GO='''
package main
import "github.com/arcships/rutis/go/rutis"

type Probe struct{}
//go:noinline
func mark(score int) int { return score+1 }
func (*Probe) Answer() int { return mark(41) }
func main(){
  rutis.Serve(rutis.Define(rutis.Plugin[struct{}]{
    Name:"test",Provides:rutis.Provides{"probe":rutis.MethodsOf[*Probe](rutis.Sync("Answer"))},
    Apply:func(ctx *rutis.Ctx,cfg struct{}) error {
      ctx.Provide("probe",&Probe{})
      return nil
    },
  }))
}
'''


def port():
    with socket.socket() as s:
        s.bind(("127.0.0.1",0))
        return s.getsockname()[1]


def until(predicate,timeout=18):
    end=time.monotonic()+timeout
    while time.monotonic()<end:
        result=predicate()
        if result: return result
        time.sleep(.025)
    raise AssertionError("no matching runtime observation")


def fail(work,reason,*args,**env):
    result=sp.run([HOST,"dev",work,"--debug",*args],env={**ENV,"RUTIS_NODE_RUNTIME":str(ROOT/"node/rutis-runtime"),**env},
                  capture_output=True,text=True,timeout=30)
    assert result.returncode==1 and reason in result.stderr,(reason,result)


@contextmanager
def live(work,stdio=True,**options):
    env=dict(ENV,RUTIS_NODE_RUNTIME=str(ROOT/"node/rutis-runtime"),
             RUTIS_BUN_RUNTIME=str(ROOT/"bun/rutis-bun"),**options)
    env.pop("PYTHONBREAKPOINT",None)
    log=work/"debug.log"
    group=sp.CREATE_NEW_PROCESS_GROUP if os.name=="nt" and not stdio else 0
    def output(): return log.read_text(errors="replace")
    with log.open("wb") as err:
        p=sp.Popen([HOST,"dev",work,"--debug",*(["--stdio","--wait-ready"] if stdio else [])],
                   cwd=work,env=env,stdin=sp.PIPE,stdout=sp.PIPE if stdio else err,stderr=err,
                   text=True,encoding="utf8",creationflags=group)
    try:
        if stdio:
            ready=receive(p)
            assert ready["ok"],ready
        yield p,output
        if stdio:
            request(p,"shutdown")
            assert p.wait(18)==0
    except BaseException:
        print(output()[-1800:],file=sys.stderr)
        raise
    finally:
        if p.poll() is None: p.kill()
        p.wait()
        if p.stdout: p.stdout.close()
        p.stdin.close()


def py(work):
    (work/"pyproject.toml").write_text('[project]\nname="demo"\n[project.entry-points."rutis.plugins"]\ndemo="app:plugin"\n')
    (work/"app.py").write_text(PY)
    file=work/"rutis.dev.json"
    write(file,{"runtimes":{"py":{"python":sys.executable}},"rows":[{"id":"demo","config":{"base":41}}]})
    fail(work,"without --stdio","--stdio")
    def call(method):
        result=sp.run([HOST,"call","--config",file,"probe."+method,"--json","--timeout","15"],
                      env=ENV,capture_output=True,text=True,timeout=25)
        assert result.returncode==0,result
        return json.loads(result.stdout)
    with live(work,False) as (p,log):
        until(lambda:"demo: running" in log())
        assert call("value")==42
        pid=call("pid")
        with concurrent.futures.ThreadPoolExecutor() as pool:
            paused=pool.submit(call,"answer")
            until(lambda:"(Pdb)" in log())
            assert not paused.done()
            p.stdin.write("p score\ncontinue\n")
            p.stdin.flush()
            assert paused.result(22)==42 and "(Pdb) 41" in log(),log()
        with Process(pid) as old:
            write(work/"app.py",PY.replace('cfg["base"]+1','cfg["base"]+2'))
            until(lambda:"reloaded" in log())
            assert call("value")==43
            replacement=call("pid")
            assert replacement!=pid
            assert old.exited()
        # pdb owns stdin. Signal the host only: broadcasting Ctrl+Break to
        # the console would also kill Python before the host could drain it.
        with Process(replacement) as current:
            p.send_signal(signal.CTRL_BREAK_EVENT if os.name=="nt" else signal.SIGTERM)
            assert p.wait(timeout=18)==0,log()
            assert current.exited(),"reloaded Python runtime survived shutdown"
    print("PASS Python project discovery, rutis.dev.json, pdb score=41, resume=42, source reload=43",flush=True)


def browser(work,lang):
    from websockets.sync.client import connect
    addr=port()
    env={"RUTIS_"+lang.upper()+"_INSPECT":str(addr)}
    write(work/"package.json",{"name":"demo","type":"module","main":"./probe.mjs"})
    if lang=="bun": (work/"bun.lock").write_text("{}")
    source=work/"probe.mjs"
    original=JS.replace("SDK",(ROOT/"node/rutis/src/index.mjs").as_uri())
    write(source,original)
    write(work/"rutis.dev.json",{"rows":[{"id":"demo","config":{"base":41}}]})
    if lang=="node":
        fail(work,"loopback host",RUTIS_NODE_INSPECT="bogus")
    with live(work,**env) as (p,log):
        endpoint=f"ws://127.0.0.1:{addr}/rutis"
        if lang=="node":
            endpoint=until(lambda:re.search(r"ws://127\.0\.0\.1:\d+/[\w-]+",log()))[0]
        assert f":{addr}/" in endpoint,endpoint
        with connect(endpoint,open_timeout=10,close_timeout=2,max_size=2**24) as ws:
            identifier=0
            scripts=[]
            def read(predicate):
                while True:
                    response=json.loads(ws.recv(timeout=12))
                    if response.get("method")=="Debugger.scriptParsed":
                        scripts.append(response["params"])
                    if predicate(response): return response
            def send(method,**params):
                nonlocal identifier
                identifier+=1
                ws.send(json.dumps(dict(id=identifier,method=method,params=params)))
                answer=read(lambda r:r.get("id")==identifier)
                assert "error" not in answer,answer
                return answer["result"]
            send("Debugger.enable")
            if lang=="bun":
                send("Debugger.setBreakpointsActive",active=True)
                send("Debugger.setPauseOnDebuggerStatements",enabled=True)
                resolved=[entry for entry in scripts if "probe.mjs" in entry["url"]]
                assert resolved,[entry["url"] for entry in scripts[-8:]]
                line=next(i for i,l in enumerate(original.splitlines()) if "debugger" in l)
                send("Debugger.setBreakpoint",location={"scriptId":resolved[-1]["scriptId"],"lineNumber":line,"columnNumber":0})
            with concurrent.futures.ThreadPoolExecutor() as pool:
                pending=pool.submit(request,p,"call",target="probe.answer")
                try:
                    frames=read(lambda r:r.get("method")=="Debugger.paused")["params"]["callFrames"]
                    assert not pending.done()
                    value=send("Debugger.evaluateOnCallFrame",callFrameId=frames[0]["callFrameId"],expression="score")
                    assert value["result"].get("value")==41,value
                    send("Debugger.resume")
                    assert pending.result(12)==42
                except BaseException:
                    p.kill()
                    raise
        write(source,original.replace("cfg.base+1","cfg.base+2"))
        until(lambda:"reloaded" in log())
        assert request(p,"call",target="probe.value")==43
    print(f"PASS {lang} project discovery, inspector score=41, resume=42, source reload=43",flush=True)


def go(work):
    (work/"main.go").write_text(GO)
    module=(ROOT/"go/rutis").as_posix()
    (work/"go.mod").write_text('module rutis.local/demo\n\ngo 1.24\nrequire github.com/arcships/rutis/go/rutis v0.0.0\nreplace github.com/arcships/rutis/go/rutis => "'+module+'"\n')
    binary=work/("demo.exe" if os.name=="nt" else "demo")
    sp.run(["go","build","-gcflags=all=-N -l","-o",binary,"."],
           cwd=work,env=dict(ENV,GOWORK="off",GOPROXY="off"),timeout=220,check=True)
    write(work/"rutis.dev.json",{"runtimes":{"go":{"binaries":[str(binary)]}},
                                 "rows":[{"id":"test","name":"go:test"}]})
    addr=port()
    with live(work,RUTIS_GO_INSPECT=str(addr)) as (p,log):
        with socket.create_connection(("127.0.0.1",addr),timeout=16) as dlv,dlv.makefile("rb") as replies:
            seq=0
            def rpc(method,**params):
                nonlocal seq
                seq+=1
                dlv.sendall((json.dumps(dict(method="RPCServer."+method,id=seq,params=[params]))+"\n").encode())
                response=json.loads(replies.readline())
                assert response["id"]==seq and not response["error"],response
                return response["result"]
            rpc("Command",name="halt")
            rpc("CreateBreakpoint",Breakpoint={"functionName":"main.mark"})
            with concurrent.futures.ThreadPoolExecutor() as pool:
                pending=pool.submit(request,p,"call",target="probe.answer")
                try:
                    state=rpc("Command",name="continue")["State"]
                    thread=state.get("currentThread",{})
                    point=thread.get("breakPoint") or thread.get("breakpoint")
                    assert point,repr(thread)[:360]
                    assert point["functionName"]=="main.mark" and not pending.done(),point
                    dlv.sendall((json.dumps(dict(method="RPCServer.Command",id=seq+1,params=[{"name":"continue"}]))+"\n").encode())
                    assert pending.result(12)==42
                except BaseException:
                    p.kill()
                    raise
    print("PASS Go Delve main.mark breakpoint, resume=42",flush=True)


if __name__=="__main__":
    if not __debug__: raise SystemExit("run with assertions enabled")
    for lang in sys.argv[2:] or ("py","node","bun","go"):
        with tempfile.TemporaryDirectory(prefix="rutis debug ") as here:
            work=Path(here)
            if lang=="py": py(work)
            elif lang=="go": go(work)
            else: browser(work,lang)
