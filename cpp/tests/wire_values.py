"""Protocol 5 value conformance against the shared, unchanged SDK fixtures."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from host import ROOT,HOST,ENV,CLOCK,request
from remote import PY,PORT,LISTEN,project,running,service,call,dial

REFERENCE=json.loads(Path(__file__).with_name("fixtures").joinpath("values-reference.json").read_bytes())
WEATHER=json.loads((ROOT/"crates/rutis-bridge/src/runtime/testing/weather.expected.json").read_bytes())
NODE=ROOT/"node/rutis-runtime"
TAGS=("date","time","instant","datetime","bigint","bytes","decimal","uuid","map","set")

def normalized(v):
    if isinstance(v,list): return [normalized(i) for i in v]
    if not isinstance(v,dict): return v
    if set(v)=={"type","value"} and v["type"] in TAGS: return normalized({"$"+v["type"]:v["value"]})
    if set(v)=={"$set"}: return {"$set":sorted(normalized(v["$set"]),key=json.dumps)}
    if set(v)=={"$map"}: return {"$map":sorted(normalized(v["$map"]),key=lambda e:json.dumps(e[0]))}
    return {k:normalized(s) for k,s in v.items()}

def weather(root,lang):
    w=project(root,lang)
    rt=dict(PY)
    if lang=="python":
        shutil.copyfile(ROOT/"python/rutis/tests/conformance_weather.py",w/"weather.py")
        name="py:weather"
    elif lang=="node":
        rt["node"]={"runtime":str(NODE)}
        name=(NODE/"test/fixtures/conformance-weather.mjs").as_uri()
    elif lang=="bun":
        package=ROOT/"bun/rutis-bun"
        rt["bun"]={"runtime":str(package)}
        name="bun:"+(package/"test/fixtures/conformance-weather.ts").as_uri()
    elif lang=="go":
        binary=w/("weather.exe" if os.name=="nt" else "weather")
        subprocess.run(["go","build","-o",binary,"./internal/fixtures/weather"],cwd=ROOT/"go/rutis",check=True,timeout=140)
        rt["go"]={"binaries":[str(binary)]}
        name="go:weather"
    else: raise ValueError(lang)
    doc={"runtimes":rt,"rows":[{"id":"clock","name":"py:clock_plugin"},{"id":"w","name":name,"config":{"city":"Oslo"}}]}
    with running(w,doc) as (p,initial):
        service(p,"weather")
        samples=call(p,"weather.samples")
        count=0
        for item in WEATHER["samples"]:
            key=item["sample"]
            if not key.startswith(("node" if lang=="bun" else lang)+"/value-"): continue
            assert key in samples,(lang,key,samples)
            ok="throws" not in item
            answer=request(p,"call",target="weather.sample",args=[key],ok=ok)
            if ok:
                assert normalized(answer)==normalized(item["returns"]),(key,answer,item)
            assert request(p,"call",target="weather.echo",args=[{"check":count}])=={"check":count}
            count+=1
        assert count>0 and request(p,"status")["runtimes"]==initial["runtimes"]
        print("PASS weather",lang,count,"typed positive/negative samples, stable sessions",flush=True)

EXTRA="""
    class Bridge:
        def echo(self,value): return value
        def use_cb(self,value): return value[1]("hi")
        def nested(self): return {1:{"letters":{"b","a"}},"1":b"abc"}
    ctx.provide("bridge",Bridge())
    ctx.on("send-map",lambda value: value)
"""
CHECK="""
    const bridge=ctx.use('bridge')
    ctx.provide('extra',{async check(){
      const map=bridge.nested()
      const answer=await ctx.serial('send-map',map)
      const results=[]
      for (const value of [new Map([[1,'a'],[true,'b']]), new Set([1,1n])]) {
        try {bridge.echo(value); results.push(false)} catch(e) {results.push(String(e).includes('lose an entry') || String(e).includes('equal in Python'))}
      }
      const same=bridge.echo(new Map([['fn',x=>'hi '+x]]))
      return [map instanceof Map,answer instanceof Map,answer.get(1).letters instanceof Set,
        [...answer.get('1')],...results,bridge.use_cb(new Map([[1,x=>x.toUpperCase()]])),same.get('fn')('you'),p.plain()]
    }})
"""

def bridge(root,remote=False):
    a=project(root,"py")
    b=project(root,"js") if remote else a
    py=REFERENCE["py"].replace("    ctx.provide(",EXTRA+"    ctx.provide(")
    py=py.replace('provides={"probe":','provides={"bridge":{"echo":"sync","use_cb":"sync","nested":"sync"},"probe":')
    (a/"probe.py").write_text(py,encoding="utf8")
    js=REFERENCE["js"].replace("SDK",(ROOT/"node/rutis/src/index.mjs").as_uri())
    js=js.replace("['probe']","['probe','bridge']").replace("  ctx.provide('reader'",CHECK+"  ctx.provide('reader'")
    (b/"reader.mjs").write_text(js,encoding="utf8")
    row={"id":"probe","name":"py:probe"}
    reader={"id":"reader","name":"./reader.mjs"}
    rt={"node":{"runtime":str(NODE)}}
    def check(p):
        service(p,"reader")
        actual=call(p,"reader.read")
        assert actual==REFERENCE["rust_values"],actual
        out=call(p,"extra.check")
        assert out==[True,True,True,[97,98,99],True,True,"HI","hi you",17],out
        assert request(p,"status")["rows"]["reader"]["state"]=="running"
        print("PASS Python ->",("second C++ node ->" if remote else "C++ ->"),"Node maps, sets, events, callbacks, collision rejection",flush=True)
    if remote:
        with running(a,{"id":"office","listen":[PORT],"runtimes":PY,"rows":[LISTEN,row]}) as (server,state):
            peer=dial("office","ws://"+state["listeners"]["public"]+"/rutis")
            with running(b,{"id":"main","runtimes":rt,"rows":[peer,reader]}) as (p,_): check(p)
    else:
        with running(a,{"runtimes":{**PY,**rt},"rows":[row,reader]}) as (p,_): check(p)

if __name__=="__main__":
    with tempfile.TemporaryDirectory(prefix="rutis typed ") as tmp:
        w=Path(tmp)
        for mode in sys.argv[2:] or ["python","node","go","local","remote"]:
            if mode in ("local","remote"):
                folder=w/mode
                folder.mkdir()
                bridge(folder,mode=="remote")
            else: weather(w,mode)
