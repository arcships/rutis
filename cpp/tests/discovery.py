"""Use a published-format Go binary, a trusted discovery directory and real restarts."""
from pathlib import Path
import json
import os
import shutil
import sys
import subprocess
import tempfile
from framework import gone
from remote import PY,PROVIDER,project,request,running,until,service,call
from host import ROOT,HOST,ENV

def test(root,swift=None):
    language='swift' if swift else 'go'
    other_language='go' if swift else 'swift'
    w=project(root,"app")
    folder=w/"plugins"
    folder.mkdir()
    suffix=".EXE" if os.name=="nt" else ""
    binary=folder/("Weather.Tools"+suffix)
    if swift:
        shutil.copy2(swift,binary)
    else:
        subprocess.run(["go","build","-o",binary,"./internal/fixtures/weather"],cwd=ROOT/"go/rutis",timeout=150,check=True)
    shutil.copy2(binary,folder/(".ignore"+suffix))
    foreign=folder/("foreign"+suffix)
    foreign.write_bytes(b"not an SDK binary")
    foreign.chmod(0o755)
    row={"id":"weather","name":language+":weather","config":{"city":"Oslo"}}
    endpoint=language+"-weather-tools"
    settings={"dir":"plugins","idle":1}
    data={"runtimes":{**PY,language:settings},"rows":[row]}
    file=w/"rutis.json"
    def reload(p):
        file.write_text(json.dumps(data))
        return request(p,"reload")
    with running(w,data) as (p,s):
        assert s["rows"]["weather"]["missing"]==["clock"] and not s["runtimes"],s
        assert request(p,"inspect")["binaries"][endpoint]["state"]=="dormant"
        data["rows"].append(PROVIDER)
        reload(p)
        pid=service(p,"weather")["runtimes"][endpoint]
        assert call(p,"weather.today")=="Oslo at 42"
        row["disabled"]=True
        assert reload(p)["runtimes"][endpoint]==pid
        row["disabled"]=False
        assert reload(p)["runtimes"][endpoint]==pid
        data["rows"].pop()
        assert reload(p)["rows"]["weather"]["missing"]==["clock"]
        until(p,lambda s:endpoint not in s["runtimes"])
        gone(pid)
        request(p,"call",target="weather.today",ok=False)
        data["rows"].append(PROVIDER)
        state=reload(p)
        assert state["runtimes"][endpoint]!=pid and call(p,"weather.today")=="Oslo at 42"
        current=state["runtimes"][endpoint]
        before=state["rows"]["weather"]
        # Same advertised plugin from two binaries must never pick one arbitrarily.
        duplicate=folder/("copy"+suffix)
        shutil.copy2(binary,duplicate)
        assert "ambiguous binary" in request(p,"reload",ok=False)
        assert request(p,"status")["rows"]["weather"]==before and call(p,"weather.today")=="Oslo at 42"
        duplicate.unlink()
        row["disabled"]=True
        data["runtimes"].pop(language)
        assert endpoint not in reload(p)["runtimes"]
        gone(current)
    print("PASS offline manifest gating, same-PID idle reuse, idle stop, lazy restart, ambiguous rollback and adapter removal",flush=True)
    eager={"runtimes":{language:{"start":"eager","binaries":[str(binary)]}},"rows":[]}
    with running(w,eager) as (p,s):
        pid=s["runtimes"][endpoint]
        assert request(p,"inspect")["binaries"][endpoint]["start"]=="eager"
        assert request(p,"reload")["runtimes"][endpoint]==pid
        file.write_text('{"rows":[]}')
        assert not request(p,"reload")["runtimes"]
        gone(pid)
    other=folder/("Weather-Tools"+suffix)
    shutil.copy2(binary,other)
    for lang,options,why in [(language,{"dir":"plugins"},"duplicate runtime"),
            (other_language,{"binaries":[str(binary)]},other_language+" SDK marker"),
            (language,{"binaries":[str(foreign)]},language+" SDK marker"),
            (language,{"binaries":["missing"]},"missing executable"),
            (language,{"dir":"absent"},"missing runtime directory")]:
        options["start"]="eager"
        file.write_text(json.dumps({"rows":[],"runtimes":{lang:options}}))
        p=subprocess.run([HOST,"check"],cwd=w,env=ENV,capture_output=True,text=True,timeout=12)
        assert p.returncode==1 and why in p.stderr,(p,why)
    print("PASS eager start without rows, SDK markers, hidden neighbours, endpoint collision and missing binaries",flush=True)

if __name__=="__main__":
    with tempfile.TemporaryDirectory(prefix="rutis binary ") as tmp:
        if not __debug__: raise SystemExit("run with assertions enabled")
        if len(sys.argv)>2: assert len(sys.argv)==4 and sys.argv[2]=="--swift"
        test(Path(tmp),Path(sys.argv[3]).resolve() if len(sys.argv)>2 else None)
