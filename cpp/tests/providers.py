"""A single, unchanged consumer follows providers across languages and nodes."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess as sp
import tempfile
from host import ROOT, ENV, request
from remote import running, project, dial, service, until, call, PROVIDER, LISTEN, PORT, PY

READER="""
import inspect
from rutis import define_plugin

def apply(ctx, config):
    weather=ctx.use('weather')
    class Reader:
        async def read(self):
            reply=weather.today()
            return await reply if inspect.isawaitable(reply) else reply
    ctx.provide('journey',Reader())

plugin=define_plugin(apply,inject=['weather'])
"""
VALUE="""
from rutis import define_plugin
def apply(ctx, config):
    class Service:
        def today(self): return config["value"]
    ctx.provide("weather",Service())
plugin=define_plugin(apply,provides={"weather":{"today":"sync"}})
"""
JS="""
import {definePlugin} from 'SDK'
export default definePlugin({
    provides:{weather:{today:"async"}},
    apply(ctx){ctx.provide("weather",{async today(){return "LANG"}})}
})
"""
CPP="""
#include <rutis/module.hpp>
void plugin(rutis::Module& ctx){
    if (ctx.handle("weather","today")) ctx.reply(ctx.string("cpp"));
}
"""


def rotate(work,opts):
    home=project(work,"home")
    office=project(work,"office")
    for directory in (home,office):
        (directory/"report.py").write_text(VALUE)
    reader=home/"consumer.py"
    reader.write_text(READER)
    fixed=[{"id":"reading","name":"py:consumer","config":{"unit":"celsius"}},PROVIDER]
    proof=hashlib.sha256(reader.read_bytes()+json.dumps(fixed).encode()).hexdigest()
    runtime={**PY}
    providers=[]
    def add(lang,name,value,**row):
        providers.append((lang,{"id":"weatherrow","name":name,**row},value))
    if "cpp" in opts.languages:
        (home/"station").mkdir()
        (home/"station/plugin.cpp").write_text(CPP)
        runtime["cpp"]={}
        add("cpp","cpp:station","cpp")
    add("python","py:report","python",config={"value":"python"})
    for lang in ("node","bun"):
        if lang not in opts.languages: continue
        runtime[lang]={"runtime":str(ROOT/("node/rutis-runtime" if lang=="node" else "bun/rutis-bun"))}
        file=lang+"station.mjs"
        (home/file).write_text(JS.replace("SDK",(ROOT/"node/rutis/src/index.mjs").as_uri()).replace("LANG",lang))
        add(lang,lang+":./"+file,lang)
    for lang in ("go","swift","rust"):
        binary=getattr(opts,lang,None)
        if lang=="go" and "go" in opts.languages:
            binary=work/("weather.exe" if os.name=="nt" else "weather")
            sp.run(["go","build","-o",binary,"./internal/fixtures/weather"],cwd=ROOT/"go/rutis",check=True,timeout=240)
        if binary:
            runtime[lang]={"binaries":[str(binary.resolve())]}
            # The consuming host has no compiler on PATH. This is an ordinary
            # platform executable using the same host session as other SDKs.
            if lang=="rust": add(lang,"rust:weather","rust")
            else: add(lang,lang+":weather",lang+" at 42",config={"city":lang})
    stripped=os.pathsep.join(d for d in ENV["PATH"].split(os.pathsep)
                             if d and not any(shutil.which(n,path=d) for n in ("cargo","rustc")))
    saved=[]
    doc={"id":"main","runtimes":runtime,"rows":fixed.copy()}
    file=home/"rutis.json"
    def reload(p):
        file.write_text(json.dumps(doc))
        return request(p,"reload")
    remote={"id":"office","runtimes":PY,"listen":[PORT],"rows":[LISTEN,
             {"id":"remote","name":"py:report","config":{"value":"remote"}}]}
    with running(office,remote,PATH=stripped) as (other,info),running(home,doc,PATH=stripped) as (p,start):
        healthy=start["rows"]["provider"]
        assert start["rows"]["reading"]["missing"]==["weather"],start
        providers.append(("remote",dial("office","ws://"+info["listeners"]["public"]+"/rutis"),"remote"))
        for lang,row,value in providers:
            doc["rows"]=fixed+[row]
            reload(p)
            current=service(p,"journey")
            generation=current["rows"]["reading"]["generation"]
            assert generation not in {v["generation"] for v in saved}
            assert call(p,"journey.read")==value,(lang,value,current)
            assert current["rows"]["provider"]==healthy and call(p,"clock.now")==42
            assert hashlib.sha256(reader.read_bytes()+json.dumps(doc["rows"][:2]).encode()).hexdigest()==proof
            doc["rows"]=fixed.copy()
            reload(p)
            blocked=until(p,lambda st:st["rows"].get("reading",{}).get("missing")==["weather"])
            assert "journey" not in blocked["services"] and "weather" not in blocked["services"]
            assert blocked["rows"]["provider"]==healthy and call(p,"clock.now")==42
            saved.append({"language":lang,"value":value,"generation":generation,
                          "blocked":blocked["rows"]["reading"]["missing"],"sibling":healthy["generation"]})
            print("PASS",lang,value,"generation",generation,"waiting weather, sibling",healthy["generation"],flush=True)
    if opts.evidence: opts.evidence.write_text(json.dumps({"reader":proof,"providers":saved},indent=2)+"\n")


if __name__=="__main__":
    parser=argparse.ArgumentParser()
    parser.add_argument("host")
    parser.add_argument("languages",nargs="*",choices=("cpp","node","bun","go"))
    parser.add_argument("--swift",type=Path)
    parser.add_argument("--rust",type=Path)
    parser.add_argument("--evidence",type=Path)
    with tempfile.TemporaryDirectory(prefix="rutis services ") as tmp:
        rotate(Path(tmp).resolve(),parser.parse_args())
