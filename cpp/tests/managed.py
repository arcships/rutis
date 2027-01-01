"""The same timer lifetime in three real SDK processes under the C++ host."""
from pathlib import Path
import json
import sys
import tempfile
import time

from host import ROOT, request
from reload import live, write

PYTHON = '''
import asyncio, os
from rutis import define_plugin

def log(s):
    with open("trace","a") as f: print(s, file=f)

def apply(ctx,cfg):
    ctx.effect(lambda:log("cleanup"))
    ctx.timeout(0,lambda:log("once"))
    def fail(): raise ValueError("broken tick")
    ctx.timeout(0,fail)
    drop=ctx.timeout(.012,lambda:log("dropped"))
    drop()
    drop()
    count=0
    async def tick():
        nonlocal count
        log("start")
        await asyncio.sleep(.02)
        log("end")
        count+=1
        if count==3:
            stop()
            stop()
            log("self")
    stop=ctx.interval(.004,tick)
    async def running():
        log("inflight")
        try:
            await asyncio.sleep(30)
            log("expired")
        except asyncio.CancelledError:
            log("cancelled")
            raise
    class Service:
        def arm(self):
            ctx.interval(.001,running)
            return os.getpid()
    ctx.provide("task",Service())

plugin=define_plugin(apply,provides={"task":{"arm":"sync"}})
'''
HEALTH_PY='''
import os
from rutis import define_plugin
def apply(ctx,cfg):
    class Health:
        def pid(self): return os.getpid()
    ctx.provide("health",Health())
plugin=define_plugin(apply,provides={"health":{"pid":"sync"}})
'''

JS=r'''
import {definePlugin} from 'SDK'
import {appendFileSync} from 'node:fs'
const log=x=>appendFileSync(TRACE_FILE,x+"\n")
const wait=ms=>new Promise(resolve=>setTimeout(resolve,ms))
export default definePlugin({
  name:"heartbeat",
  provides:{task:{arm:"sync"}},
  apply(ctx) {
    ctx.effect(()=>log("cleanup"))
    ctx.timeout(0,()=>log("once"))
    ctx.timeout(0,async()=>{throw Error("broken tick")})
    const drop=ctx.timeout(12,()=>log("dropped"))
    drop()
    drop()
    let count=0
    const stop=ctx.interval(4,async()=>{
      log("start")
      await wait(20)
      log("end")
      if (++count===3) {
        stop()
        stop()
        log("self")
      }
    })
    ctx.provide("task",{arm(){
      ctx.interval(1,async()=>{
        log("inflight")
        await wait(250)
        log("settled")
      })
      return process.pid
    }})
  }
})
'''
HEALTH_JS='''
import {definePlugin} from 'SDK'
export default definePlugin({
  provides:{health:{pid:"sync"}},
  apply(ctx){ctx.provide("health",{pid:()=>process.pid})}
})
'''


def verify(path,lang):
    if lang=="py":
        runtimes={"py":{"python":sys.executable}}
        def plugin(name,py,js):
            (path/(name+".py")).write_text(py)
            return "py:"+name
    else:
        assert lang in {"node","bun"}
        runtime=ROOT/("node/rutis-runtime" if lang=="node" else "bun/rutis-bun")
        runtimes={lang:{"runtime":str(runtime)}}
        def plugin(name,py,js):
            (path/(name+".mjs")).write_text(js.replace("SDK",(ROOT/"node/rutis/src/index.mjs").as_uri())
                .replace("TRACE_FILE",json.dumps(str(path/"trace"))))
            return ("./" if lang=="node" else "bun:./")+name+".mjs"
    task={"id":"heartbeat","name":plugin("heartbeat",PYTHON,JS)}
    health={"id":"stay","name":plugin("healthy",HEALTH_PY,HEALTH_JS)}
    def rows(*rows):
        write(path/"rutis.json",{"runtimes":runtimes,"rows":list(rows)})
    def log():
        file=path/"trace"
        return file.read_text().splitlines() if file.exists() else []
    def wait(item):
        deadline=time.monotonic()+12
        while item not in log():
            assert time.monotonic()<deadline,log()
            time.sleep(.005)
    rows(task,health)
    with live(path,"run") as (p,state):
        def call(target): return request(p,"call",target=target)
        pid=call("health.pid")
        wait("self")
        assert log().count("once")==1 and [x for x in log() if x!="once"]==["start","end"]*3+["self"],log()
        assert pid==call("task.arm")
        wait("inflight")
        rows(health)
        request(p,"reload")
        expected="cancelled" if lang=="py" else "settled"
        assert log()[-3:]==["inflight",expected,"cleanup"],log()
        after=log()
        assert call("health.pid")==pid and request(p,"status")["runtimes"]==state["runtimes"]
        time.sleep(.32)
        assert log()==after,log()
        errors=(path/"stderr.log").read_text(errors="replace")
        assert any("heartbeat" in line and "timer" in line and "broken tick" in line for line in errors.splitlines()),errors
    assert log()==after
    print(f"PASS {lang} once, repeat, self-cancel, timer failure and in-flight {expected} before teardown, sibling PID stable")


if __name__=="__main__":
    if not __debug__: raise SystemExit("run with assertions enabled")
    for runtime in sys.argv[2:] or ["py","node","bun"]:
        with tempfile.TemporaryDirectory(prefix="rutis managed ") as root:
            verify(Path(root),runtime)
