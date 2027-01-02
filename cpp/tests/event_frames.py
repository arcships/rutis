"""Frame ordering, cleanup sender lifetime and catalog checks."""
from pathlib import Path
import json
import shutil
import subprocess
import sys
import tempfile
from framework import running
from host import request, ENV, HOST

def frames(root,mode):
    # Python resolves the private test runner before PYTHONPATH.
    shutil.copy2(Path(__file__).with_name("frame_peer.py"),root/"rutis.py")
    config={"runtimes":{"py":{"python":sys.executable}},
            "rows":[{"id":"a","name":"py:a"},{"id":"b","name":"py:b"}]}
    if mode=="loading":
        (root/"end-before-load").touch()
        config["rows"].pop(0)
    (root/"rutis.json").write_text(json.dumps(config))
    with running(root) as (p,initial):
        assert len(initial["runtimes"])==1 and initial["services"]["probe"]=="b",initial
        if mode=="loading":
            config["rows"].append({"id":"a","name":"py:a"})
            (root/"rutis.json").write_text(json.dumps(config))
            failure=request(p,"reload",ok=False)
            assert "ended before load reply" in str(failure),failure
            assert "a" not in request(p,"status")["rows"]
            assert "a1" not in request(p,"call",target="probe.fire",args=[mode])
            assert "stale" not in request(p,"call",target="probe.calls")
            counts=request(p,"inspect")["resources"]
            assert counts["listeners"]==1 and counts["wire_rows"]==1 and counts["pending_failures"]==0,counts
            print("PASS frames loading",flush=True)
            return
        assert request(p,"call",target="probe.fire",args=[mode])==[]
        if mode=="off":
            request(p,"call",target="rutis/loader.remove",args=["a"])
        else:
            assert request(p,"status")["rows"]["a"]["state"]=="failed"
        assert request(p,"call",target="probe.calls")==["b1"]
        request(p,"call",target="probe.late")
        released=request(p,"call",target="probe.released")
        assert sorted(released)==["old-announced","old-declared"],released
        assert request(p,"call",target="probe.calls")==["b1"]
        counts=request(p,"inspect")["resources"]
        assert counts["listeners"]==1 and counts["wire_rows"]==1 and counts["slots"]==1,counts
        assert counts["leases"]==counts["pending_failures"]==counts["releases"]==0,counts
    lines=(root/"frames").read_text().splitlines()
    if mode=="hung":
        assert lines[0].startswith("started ") and lines[1]=="cancel "+lines[0].split()[1],lines
        lines=lines[2:]
        assert counts["wire_pending"]==0,counts
    assert lines==["cleanup b1","expired"],lines
    print("PASS frames",mode,flush=True)

def catalog(root):
    (root/"sender.py").write_text("from rutis import define_plugin\nplugin=define_plugin(lambda ctx,config:None, events={'message':'emit'})\n")
    config={"runtimes":{"py":{"python":sys.executable}},"rows":[{"id":"e","name":"py:sender"}],
            "events":{"message":{"mode":"bail"}}}
    for policy,strict,code in [("warn",False,0),("warn",True,1),("error",False,1)]:
        config["events"]["message"]["on_mismatch"]=policy
        (root/"rutis.json").write_text(json.dumps(config))
        result=subprocess.run([HOST,"check",*(["--strict"] if strict else [])],cwd=root,env=ENV,
                              capture_output=True,text=True,timeout=15)
        assert result.returncode==code and "event message declares emit, catalog expects bail" in result.stderr,result
    print("PASS catalog warn=0 strict=1 error=1")

if __name__=="__main__":
    for test in ("loading","ended","failed","off","hung","catalog"):
        with tempfile.TemporaryDirectory(prefix="rutis frames ") as temp:
            if test=="catalog":
                catalog(Path(temp))
            else:
                frames(Path(temp),test)
