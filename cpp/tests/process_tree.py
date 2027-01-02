"""Runtime lifetimes in a CLI and a native embedding, including forced exit."""
from contextlib import contextmanager
import json
import os
from pathlib import Path
import subprocess as sp
import sys
import tempfile
import time
from host import ENV, HOST, ROOT, receive
from signals import Process

PEER="""
import os, socket, sys
from pathlib import Path
s=socket.create_connection(("127.0.0.1",int(sys.argv[1].split(":")[-1])),timeout=15)
s.sendall((os.environ.pop("RUTIS_CHANNEL_TOKEN")+"\\n").encode())
for line in s.makefile("rb"):
    assert line==b"who\\n"
    s.sendall((str(os.getpid())+"\\n").encode())
Path(str(os.getpid())+".closed").touch()
"""

PYTHON="""
from pathlib import Path
import os, time
from rutis import define_plugin
def busy(stage):
    Path(stage).write_text(str(os.getpid()))
    until=time.monotonic()+45
    while time.monotonic()<until: pass
def apply(ctx, cfg):
    if cfg["loading"]: busy("loading")
    class Probe:
        def block(self): busy("busy")
    ctx.provide("probe", Probe())
    ctx.effect(lambda: Path("closed").touch())
plugin=define_plugin(apply,provides={"probe":{"block":"sync"}})
"""

NODE="""
import {definePlugin} from 'SDK'
import {writeFileSync} from 'node:fs'
function busy(stage) {
  writeFileSync(new URL(stage,import.meta.url), String(process.pid))
  const until=Date.now()+45000
  while(Date.now()<until) {}
}
export default definePlugin({provides:{probe:{block:"sync"}},
  apply(ctx,config) {
    if(config.loading) busy('loading')
    ctx.provide('probe',{block(){busy('busy')}})
    ctx.effect(()=>writeFileSync(new URL('closed',import.meta.url),''))
  }
})
"""

GO="""
package main
import (
    "context"
    "os"
    "strconv"
    "time"
    "github.com/arcships/rutis/go/rutis"
)
type Config struct { Loading bool `json:"loading"` }
type Probe struct {}
func busy(stage string) {
    if err:=os.WriteFile(stage,[]byte(strconv.Itoa(os.Getpid())),0600); err!=nil {panic(err)}
    until:=time.Now().Add(45*time.Second)
    for time.Now().Before(until) {}
}
func (*Probe) Block() {busy("busy")}
func main() {
    rutis.Serve(rutis.Define(rutis.Plugin[Config]{
        Name:"probe",Provides:rutis.Provides{"probe":rutis.MethodsOf[*Probe](rutis.Sync("Block"))},
        Apply:func(ctx *rutis.Ctx,config Config) error {
            if config.Loading {busy("loading")}
            ctx.Provide("probe",&Probe{})
            ctx.Effect(func(context.Context) error {return os.WriteFile("closed",nil,0600)})
            return nil
        },
    }))
}
"""


def build_go(root):
    (root/"main.go").write_text(GO)
    module=(ROOT/"go/rutis").as_posix()
    (root/"go.mod").write_text('module rutis.local/process\n\ngo 1.24\nrequire github.com/arcships/rutis/go/rutis v0.0.0\nreplace github.com/arcships/rutis/go/rutis => "'+module+'"\n')
    binary=root/("test.exe" if os.name=="nt" else "test")
    sp.run(["go","build","-o",binary,"."],env=dict(ENV,GOWORK="off",GOPROXY="off"),cwd=root,check=True,timeout=140)
    return binary


@contextmanager
def process(args,work):
    p=sp.Popen(args,env=ENV,cwd=work,stdin=sp.PIPE,stdout=sp.PIPE,text=True)
    try: yield p
    finally:
        if p.poll() is None: p.kill()
        p.wait()
        p.stdin.close()
        p.stdout.close()


def handles(owner):
    if os.name=="nt":
        import ctypes as c
        count=c.c_uint()
        assert owner.k.GetProcessHandleCount(owner.handle,c.byref(count))
        return count.value
    directory=Path(f"/proc/{owner.pid}/fd")
    if directory.is_dir(): return len(list(directory.iterdir()))
    return len(sp.check_output(["lsof","-p",str(owner.pid),"-Ff"],text=True).splitlines())


def siblings(root,exe):
    (root/"peer.py").write_text(PEER)
    with process([exe,sys.executable],root) as p,Process(p.pid) as owner:
        usage=[]
        for _ in range(8):
            message=p.stdout.readline().strip()
            assert message=="closed",(message,usage)
            usage.append(handles(owner))
            p.stdin.write("next\n")
            p.stdin.flush()
        assert p.wait(10)==0
        assert max(usage[2:])<=usage[1]+2 and usage[-1]<=usage[1]+1,usage
        print("PASS two concurrent channels, alternate EOF, handle samples",usage,flush=True)


def marker(file,process):
    end=time.monotonic()+28
    while time.monotonic()<end:
        if file.exists() and file.read_text().isdigit(): return int(file.read_text())
        if process.poll() is not None: break
        time.sleep(.01)
    raise AssertionError((file,process.poll()))


def scenario(work,lang,binary,owner,stage):
    if lang=="py":
        (work/"probe.py").write_text(PYTHON)
        name="py:probe"
        runtime={"py":{"python":sys.executable}}
    elif lang=="node":
        (work/"probe.mjs").write_text(NODE.replace("SDK",(ROOT/"node/rutis/src/index.mjs").as_uri()))
        (work/"package.json").write_text('{"type":"module"}')
        name="./probe.mjs"
        runtime={"node":{"runtime":str(ROOT/"node/rutis-runtime")}}
    elif lang=="go":
        name="go:probe"
        runtime={"go":{"binaries":[str(binary)]}}
    else: raise AssertionError(lang)
    doc={"runtimes":runtime,"rows":[{"name":name,"id":"test","config":{"loading":stage=="loading"}}]}
    (work/"rutis.json").write_text(json.dumps(doc))
    command=[owner] if owner else [HOST,"run","--stdio","--wait-ready"]
    with process(command,work) as p:
        if stage=="loading": pid=marker(work/stage,p)
        else:
            state=receive(p)["value"]
            assert state["rows"]["test"]["state"]=="running",state
            pid,=state["runtimes"].values()
        with Process(pid) as child:
            if stage=="drop":
                p.stdin.write("drop\n")
                p.stdin.flush()
                assert p.stdout.readline().strip()=="dropped"
                assert p.wait(10)==0
                assert (work/"closed").is_file(),lang
            else:
                if stage=="busy":
                    p.stdin.write('busy\n' if owner else '{"op":"call","target":"probe.block"}\n')
                    p.stdin.flush()
                    assert marker(work/stage,p)==pid
                assert p.poll() is None and not child.exited(0)
                p.kill()
                p.wait(6)
            assert child.exited(),(stage,lang,pid)
    print("PASS",lang,"embed" if owner else "cli",stage,flush=True)


if __name__=="__main__":
    owner=Path(sys.argv[2]).resolve()
    languages=sys.argv[3:] or ["py"]
    with tempfile.TemporaryDirectory(prefix="rutis child ") as d:
        root=Path(d)
        if "py" in languages: siblings(root,owner)
        for lang in languages:
            binary=build_go(root) if lang=="go" else None
            for exe in (None,owner):
                for stage in ["idle","busy","loading"]+(["drop"] if exe else []):
                    with tempfile.TemporaryDirectory(prefix="rutis tree ") as w:
                        scenario(Path(w),lang,binary,exe,stage)
