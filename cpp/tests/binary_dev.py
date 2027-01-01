"""Build only changed local Go/Swift plugins. Keep the last valid binary live."""
import argparse
import json
from pathlib import Path
import queue
import subprocess as sp
import sys
import tempfile
import threading
import time

from language_packages import Project


def test(work,opts,kind):
    cli=Project(work,opts)
    name=kind+"sample"
    cli(work,"new",name,"--kind",kind)
    root=work/name
    cli.env["RUSTC"]=cli.env["CARGO"]=str(root/"no-compiler")
    source=root/name/("main.go" if kind=="go" else f"Sources/{name}/main.swift")
    exe=root/name/"bin"/(name+(".exe" if sys.platform=="win32" else ""))
    initial=source.read_text(encoding="utf8")
    process=sp.Popen([sys.executable,"-u","-B",cli.tool,"-C",root,"dev","--stdio"],env=cli.env,
                     stdin=sp.PIPE,stdout=sp.PIPE,stderr=sp.STDOUT,text=True,encoding="utf8",errors="replace")
    messages=queue.Queue()
    def collect():
        for line in process.stdout: messages.put(line.strip())
        messages.put(None)
    thread=threading.Thread(target=collect,daemon=True)
    thread.start()
    def read(prefix,timeout=120):
        end=time.monotonic()+timeout
        seen=[]
        while True:
            try: line=messages.get(timeout=max(0,end-time.monotonic()))
            except queue.Empty: raise AssertionError((prefix,seen[-15:]))
            assert line is not None,(process.poll(),prefix,seen[-15:])
            if line.startswith(prefix): return line
            seen.append(line[:400])
    def request(op,**kwargs):
        process.stdin.write(json.dumps({"op":op,**kwargs})+"\n")
        process.stdin.flush()
        reply=json.loads(read("rutis> ")[7:])
        assert reply["ok"],reply
        return reply["value"]
    def call(): return request("call",target=name+".read")
    def generation(): return request("status")["rows"][name]["generation"]
    try:
        assert json.loads(read("rutis> ",2100)[7:])["ok"]
        assert call()==1
        first=generation()
        old=exe.stat().st_mtime_ns
        source.write_text(initial+"\ninvalid syntax here\n",encoding="utf8")
        read(f"rutis: {name} build rejected.",320)
        assert generation()==first and call()==1 and exe.stat().st_mtime_ns==old
        print("PASS",kind,"broken source retained generation",flush=True)
        updated=initial.replace("return 1, nil","return 42, nil").replace("{ 1 }","{ 42 }")
        assert updated!=initial
        source.write_text(updated,encoding="utf8")
        read("rutis-host: reloaded",320)
        assert generation()!=first and call()==42
        request("shutdown")
        assert process.wait(timeout=25)==0
        print("PASS",kind,"1 -> rejected -> 42",flush=True)
    finally:
        if process.poll() is None:
            process.stdin.close()
            try: process.wait(timeout=25)
            except sp.TimeoutExpired:
                process.terminate()
                process.wait(timeout=10)
        thread.join(timeout=5)
    cli.consumer()
    assert cli(root,"invoke",name+".read")=="42"
    print("PASS",kind,"cold restart without compiler",flush=True)


if __name__=="__main__":
    parser=argparse.ArgumentParser()
    parser.add_argument("host")
    parser.add_argument("languages",nargs="+",choices=("go","swift"))
    parser.add_argument("--tool",type=Path,default=Path(__file__).resolve().parents[1]/"tools/rutis.py")
    opts=parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="rutis dev ") as d:
        for kind in opts.languages: test(Path(d),opts,kind)
