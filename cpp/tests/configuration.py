"""Executable contract for check, embedding, run/dev, reload and released projects."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
from host import HOST, ENV, ROOT, request
from framework import running

FIXTURES=ROOT/"tests/fixtures/persisted"
DATA=json.loads(Path(__file__).with_name("fixtures").joinpath("config-reference.json").read_bytes())
PYTHON={"py":{"python":sys.executable}}
ROW={"id":"probe","name":"py:probe"}
SHUTDOWN='{"op":"shutdown"}\n'

def invoke(folder,*args):
    return subprocess.run([HOST,*args],env=ENV,cwd=folder,timeout=20,input=SHUTDOWN,
                          text=True,capture_output=True,encoding="utf-8",errors="replace")

def historical():
    count=0
    for file in sorted(FIXTURES.glob("*/rutis.json")):
        source=file.read_bytes()
        p=invoke(file.parent,"normalize")
        assert p.returncode==0,(file,p.stderr)
        actual=json.loads(p.stdout.replace(file.parent.as_uri(),"file://<dir>")
                         .replace(file.parent.as_posix(),"<dir>"))
        expected=json.loads(file.with_name("rutis.expected.json").read_bytes())
        for key in ("installed","observability"):
            if key in json.loads(source):
                assert actual.pop(key)==json.loads(source)[key],(key,file)
        assert actual==expected,(file,[(k,actual.get(k),expected.get(k)) for k in set(actual)|set(expected)
                                      if actual.get(k)!=expected.get(k)])
        assert source==file.read_bytes()
        count+=1
    assert count>=28,count
    errors={"format-99":"upgrade rutis-host","go-binary-row":"write go:resolver",
            "swift-binary-row":"write swift:clipboard","runtimes-remote":"rutis-host/dial"}
    seen=set()
    for f in sorted((FIXTURES/"rejected").glob("*/rutis.json")):
        case=f.parent.name
        seen.add(case)
        source=f.read_bytes()
        p=invoke(f.parent,"normalize")
        if f.with_suffix(".error").exists():
            assert p.returncode==1 and errors[case] in p.stderr,(case,p)
            exact=f.with_suffix(".error").read_text().strip().split(": ",1)[1]
            if case!="runtimes-remote": assert exact in p.stderr,p
        else:
            assert p.returncode==0 and f.with_suffix(".check").exists()
            p=invoke(f.parent,"check")
            assert p.returncode==1 and "rutis-bridge/peer" in p.stderr and "rutis-host/dial" in p.stderr,p
        assert f.read_bytes()==source
    assert seen==set(errors)|{"peer-rows"}
    print("PASS normalize",count,"released versions and",len(seen),"rejected projects",flush=True)

def cases():
    assert len(DATA["config"])==23
    for test in DATA["config"]:
        name=test["case"]
        doc=json.loads(json.dumps(test["input"]).replace('"<python>"',json.dumps(sys.executable)))
        yield name,doc,test["rust"],name in ("unknown_row_key","missing_id","duplicate")
    for case,extra in {
        "observability.source_map":dict(observability=dict(source_map=False,mode="metrics")),
        "installed":dict(installed={"py:probe":{"from":"pypi:sample"}}),
        "py":dict(runtimes=PYTHON),
        "go":dict(runtimes={"go":{"binaries":["./unused"],"start":"on-demand","idle":2}}),
        "rows":dict(rows=[dict(ROW,id="changed")],runtimes=PYTHON),
    }.items(): yield "fixed."+case,dict(rows=[],**extra) if "rows" not in extra else extra,0,False
    for key,bad in {
        "runtimes.py.python":{"runtimes":{"py":{"python":True}}},
        "runtimes.go.start":{"runtimes":{"go":{"start":"EAGER","dir":"d"}}},
        "runtimes.go.idle":{"runtimes":{"go":{"idle":-1,"dir":"d"}}},
        "runtimes.go.binaries[0]":{"runtimes":{"go":{"binaries":[3]}}},
        "runtimes.node.typo":{"runtimes":{"node":{"typo":True}}},
        "runtimes.bun.runtime":{"runtimes":{"bun":{"runtime":[]}}},
        "runtimes.swift":{"runtimes":{"swift":{}}},
        "installed.py:bad.from":{"installed":{"py:bad":{"from":4}}},
        "installed.node:oops":{"installed":{"node:oops":{"from":"npm:oops"}}},
        "listen[0].address":{"listen":[{"name":"a","address":"[:::1]:9000"}]},
        "listen[0].token":{"listen":[{"name":"a","address":"127.0.0.1:0","token":"secret"}]},
        "need both cert and key":{"listen":[{"name":"l","address":"[::1]:0","key":"k"}]},
        "listen[1].name":{"listen":[{"name":"l","address":"[::1]:0"}]*2},
        "Format":{"Format":1},
        "id":{"id":"Uppercase"}
    }.items(): yield "!"+key,dict(bad,rows=[ROW]),1,True

def verify(w):
    file=w/"rutis.json"
    (w/"probe.py").write_text("from pathlib import Path\nPath('opened').touch()\n"+DATA["fixture"])
    n=0
    for case,doc,code,warn in cases():
        raw=json.dumps(doc).encode()
        file.write_bytes(raw)
        live=[r["id"] for r in doc["rows"] if "id" in r and not r.get("disabled")] if not code else []
        seen=sorted(set(live))
        for mode,args,rc in [("check",["--json"],code),("check",["--strict","--json"],int(bool(code or warn))),
                             ("run",["--stdio","--wait-ready"],code),("dev",["--stdio","--wait-ready"],code)]:
            marker=w/"opened"
            marker.unlink(missing_ok=True)
            p=invoke(w,mode,*args)
            assert p.returncode==rc,(case,mode,args,p.returncode,p.stderr,p.stdout)
            assert file.read_bytes()==raw
            if code:
                assert "rutis.json" in p.stderr and not marker.exists(),(case,p)
                if case.startswith("!"): assert case[1:] in p.stderr and "secret" not in p.stderr,(case,p)
            if not rc:
                if mode=="check": active=sorted(row["id"] for row in json.loads(p.stdout))
                else:
                    status=next(json.loads(line[7:])["value"] for line in p.stdout.splitlines() if line.startswith("rutis> "))
                    active=sorted(status["rows"])
                    if warn: assert status["warnings"] and "rows[" in p.stderr,(case,p)
                assert active==seen,(case,mode,active,seen)
            n+=1
    print("PASS admission",n,"checks, strict checks, run and dev starts, reference",DATA["baseline"][:8],flush=True)
    original={"rows":[dict(ROW,config={"n":3})],"runtimes":PYTHON,"format":1}
    file.write_text(json.dumps(original))
    with running(w) as (p,initial):
        for case,doc,code,warn in cases():
            if code:
                file.write_text(json.dumps(doc))
                request(p,"reload",ok=False)
                after=request(p,"status")
                assert after["last_reload"]["retained"] and after["rows"]==initial["rows"],case
                assert request(p,"call",target="probe.read")=={"n":3}
        for rows in ([ROW,ROW],[{"name":"py:probe"},ROW]):
            raw=json.dumps(dict(original,rows=rows)).encode()
            file.write_bytes(raw)
            assert list(request(p,"reload")["rows"])==["probe"]
            error=request(p,"call",target="rutis/loader.remove",args=["probe"],ok=False)
            assert "repair row ids" in error and file.read_bytes()==raw,error
        file.write_text(json.dumps(dict(original,installed={"py:probe":{"from":"pypi:test"}},rows=[dict(ROW,unknown=True)])))
        request(p,"reload")
        request(p,"call",target="rutis/loader.update",args=["probe",{"n":42}])
        saved=json.loads(file.read_bytes())
        assert saved["rows"][0]["unknown"] and saved["installed"]["py:probe"]["from"]=="pypi:test"
    with running(w) as (p,status):
        assert request(p,"call",target="probe.read")=={"n":42}
        file.write_text(json.dumps(original))
        request(p,"reload")
        assert request(p,"call",target="probe.read")=={"n":3}
    print("PASS rejected reload keeps the live generation, editable project round trip and rollback",flush=True)

if __name__=="__main__":
    historical()
    with tempfile.TemporaryDirectory(prefix="rutis admission ") as tmp:
        verify(Path(tmp))
