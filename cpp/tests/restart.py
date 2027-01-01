"""Crash only the runtime PID just observed in an isolated test host."""
import argparse
import json
import os
from pathlib import Path
import subprocess as sp
import tempfile
import time
import psutil
import shutil
from host import HOST, ROOT, ENV, receive, request
from providers import JS, VALUE
from remote import PROVIDER, PY, project, until, call, running


def defaults(work):
    doc={"runtimes":PY,"rows":[PROVIDER,{"id":"client","name":"node:./station.mjs"}]}
    missing=str(work/"unavailable")
    # Explicitly point discovery away from the developer checkout.
    with running(work,doc,RUTIS_NODE_RUNTIME=missing) as (p,start):
        assert start["rows"]["client"]["state"]=="failed",start
        assert "implicit node runtime" in start["rows"]["client"]["error"]
        assert any("configure runtimes.node" in n for n in start["warnings"])
        assert call(p,"clock.now")==42
        shutil.copytree(ROOT/"node/rutis-runtime",missing,ignore=shutil.ignore_patterns(".bin","test","dist-cache"))
        after=request(p,"reload")
        assert after["rows"]["provider"]==start["rows"]["provider"] and call(p,"weather.today")=="node"
        (Path(missing)/"src/runner.mjs").rename(Path(missing)/"src/unavailable.mjs")
        assert "implicit node runtime" in request(p,"reload",refresh=["client"],ok=False)
        assert call(p,"weather.today")=="node"
    doc["runtimes"]["node"]={}
    (work/"rutis.json").write_text(json.dumps(doc))
    p=sp.run([HOST,"run","--stdio"],cwd=work,env=dict(ENV,RUTIS_NODE_RUNTIME=missing),
             input="",capture_output=True,text=True,timeout=15)
    assert p.returncode==1 and "runtime not installed" in p.stderr,p
    print("PASS implicit default failure isolated, repaired, hot refusal and explicit startup failure",flush=True)


def scenario(work,lang,options,entry,expected,policy,source=None):
    runtime={**PY,lang:{**options,"restart":policy}}
    rows=[{"id":"station","name":entry,"config":{"city":"Oslo"} if lang in ("go","swift") else
           {"value":"python"} if lang=="py" else {}}]
    if lang!="py": rows.append(PROVIDER)
    doc={"runtimes":runtime,"rows":rows}
    (work/"rutis.json").write_text(json.dumps(doc))
    errors=work/"errors.log"
    original=source.read_text() if source else None
    with errors.open("wb") as log:
        p=sp.Popen([HOST,"run","--stdio","--wait-ready"],cwd=work,env=ENV,
                   stdin=sp.PIPE,stdout=sp.PIPE,stderr=log,text=True)
        try:
            first=receive(p)["value"]
            assert call(p,"weather.today")==expected
            name,pid=next((key,pid) for key,pid in first["runtimes"].items() if key.split("-")[0]==lang)
            child=psutil.Process(pid)
            assert child.ppid()==p.pid and child.is_running()
            if source and policy=="on-failure":
                bad=original.replace('provides={','optional=["later"],provides={').replace("provides:{","optional:['later'],provides:{")
                assert bad!=original
                source.write_text(bad)
            child.kill()
            if policy=="exit":
                assert p.wait(timeout=16)==3
                assert "stopping" in errors.read_text(errors="replace")
            else:
                down=until(p,lambda s:s["runtimes"].get(name) is None)
                assert down["rows"]["station"]["state"].startswith("waiting for runtime"),down
                assert "weather" not in down["services"]
                if lang!="py":
                    assert down["rows"]["provider"]==first["rows"]["provider"]
                    assert call(p,"clock.now")==42
                if policy=="no":
                    time.sleep(1.3)
                    assert request(p,"status")["runtimes"][name] is None
                    state=request(p,"reload",refresh=["station"])
                else:
                    if source:
                        until(p,lambda _: "plugin declaration changed" in errors.read_text(errors="replace"),12)
                        assert "weather" not in request(p,"status")["services"]
                        source.write_text(original)
                    state=until(p,lambda s:s["runtimes"].get(name) and "weather" in s["services"],18)
                assert state["runtimes"][name] and state["runtimes"][name]!=pid,state
                assert state["rows"]["station"]["generation"]!=first["rows"]["station"]["generation"]
                assert call(p,"weather.today")==expected
                if lang!="py": assert state["rows"]["provider"]==first["rows"]["provider"]
                request(p,"shutdown")
                assert p.wait(timeout=16)==0
            assert not child.is_running()
        except BaseException:
            print(errors.read_text(errors="replace")[-1200:],flush=True)
            raise
        finally:
            if p.poll() is None:
                p.kill()
                p.wait(timeout=10)
            p.stdin.close()
            p.stdout.close()
            if original: source.write_text(original)
    print("PASS",lang,policy,"declaration checked" if source and policy=="on-failure" else "",flush=True)


def test(base,args):
    work=project(base,"restart")
    for lang in args.languages:
        source=None
        if lang=="py":
            options=PY["py"]
            entry="py:station"
            source=work/"station.py"
            source.write_text(VALUE)
            expected="python"
        else:
            options={"runtime":str(ROOT/("node/rutis-runtime" if lang=="node" else "bun/rutis-bun"))}
            source=work/"station.mjs"
            source.write_text(JS.replace("SDK",(ROOT/"node/rutis/src/index.mjs").as_uri()).replace("LANG",lang))
            entry=lang+":./station.mjs"
            expected=lang
            if lang=="node": defaults(work)
        for policy in ("no","on-failure","exit"):
            scenario(work,lang,options,entry,expected,policy,source)
    for lang in ("go","swift","rust"):
        path=getattr(args,lang)
        if not path: continue
        if lang=="go":
            path=base/("weather.exe" if os.name=="nt" else "weather")
            sp.run(["go","build","-o",path,"./internal/fixtures/weather"],cwd=ROOT/"go/rutis",check=True,timeout=200)
        for policy in ("no","on-failure","exit"):
            scenario(work,lang,{"binaries":[str(path.resolve())]},lang+":weather",
                     "rust" if lang=="rust" else "Oslo at 42",policy)


if __name__=="__main__":
    parser=argparse.ArgumentParser()
    parser.add_argument("host")
    parser.add_argument("languages",nargs="*",choices=("node","bun","py"))
    parser.add_argument("--go",action="store_true")
    parser.add_argument("--swift",type=Path)
    parser.add_argument("--rust",type=Path)
    args=parser.parse_args()
    if not (args.languages or args.go or args.swift or args.rust): parser.error("select a language")
    with tempfile.TemporaryDirectory(prefix="rutis restart ") as tmp:
        test(Path(tmp),args)
