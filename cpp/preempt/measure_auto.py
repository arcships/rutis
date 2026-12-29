"""Compare legacy blocking calls and FTLC auto scheduling on the actual Core."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import statistics
import subprocess
import tempfile
from unittest.mock import patch

from measure import CPP, HERE, OUT, command, compiler, measure, median

BIN = OUT/"auto"
MODES = {"legacy": (1,4), "auto": (1,0), "parallel": (4,0)}
CASES = [
    ("legacy","tcp",0,1), ("auto","tcp",0,1),
    ("legacy","tcp",1,1), ("auto","tcp",1,1),
    ("legacy","event",5,1), ("auto","event",5,1),
    ("legacy","tcp",128,1), ("auto","tcp",128,1),
    ("auto","event",128,1), ("auto","tcp",256,40),
    ("parallel","tcp",256,40),
]


def build(src, name, workers, spares, *, auto=True, sources=(), unwind=False):
    cc = compiler(automatic=auto, async_mode=True,previous=True)
    exe = BIN/(name+".exe")
    cmd,env = command(cc,exe,src,list(sources) if auto else [src],automatic=auto,previous=True,
                      async_mode=True,workers=workers,spares=spares,unwind=unwind)
    with patch.dict(os.environ,env,clear=True):
        data = measure(cmd)
    data["exe_mib"] = exe.stat().st_size/2**20
    return exe,data


def run(exe,*args):
    return subprocess.run([exe,*map(str,args)],check=True,timeout=25,
                          text=True,stdout=subprocess.PIPE).stdout.strip()


def verify():
    checks = {}
    with tempfile.TemporaryDirectory() as tmp:
        exe,_ = build(HERE/"io_checks.cpp","check-io",1,0)
        checks["io"] = run(exe,Path(tmp)/"position.bin")
        print(checks["io"],flush=True)
    exe,_ = build(HERE/"auto_migration.cpp","check-migration",1,1)
    times = []
    for _ in range(30):
        line=run(exe)
        match = re.search(r"migrated (\d+) -> (\d+) in ([\d.]+) ms",line)
        if not match or match[1]==match[2]:
            raise RuntimeError(line)
        times.append(float(match[3]))
    checks["migration_ms"]=times
    print("PASS 30 automatic migrations with affinity checks",flush=True)
    exe,_ = build(CPP/"tests/async.cpp","check-lifecycle",4,0)
    for _ in range(10):
        run(exe,CPP/"tests/native-async.json")
    checks["lifecycle_runs"]=10
    exe,_ = build(HERE/"test.cpp","check-unwind",1,0,unwind=True)
    checks["unwind"]=run(exe)
    print(checks["unwind"],flush=True)
    return checks


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rounds",type=int,default=3)
    parser.add_argument("--report",type=Path,default=OUT/"auto-measurements.json")
    args=parser.parse_args()
    if args.rounds<1:
        parser.error("rounds must be positive")
    BIN.mkdir(parents=True,exist_ok=True)
    args.report.parent.mkdir(parents=True,exist_ok=True)
    report=dict(platform=platform.platform(),logical=os.cpu_count(),rounds=args.rounds,
                cpu=os.environ.get("PROCESSOR_IDENTIFIER"),toolchain="FTLC 0.4.27 -O3 -j4 --cache=off",
                workers_spares=MODES,checks=verify(),builds={k:[] for k in MODES},runs={})
    exe={}
    for r in range(args.rounds):
        keys=list(MODES)
        i=r%len(keys)
        for mode in keys[i:]+keys[:i]:
            exe[mode],data=build(HERE/"io_bench.cpp","io-"+mode,*MODES[mode],auto=mode!="legacy")
            report["builds"][mode].append(data)
            print("build",r+1,mode,round(data["wall_ms"]),"ms",flush=True)
    compute,_=build(HERE/"async_bench.cpp","auto-compute",1,0,sources=[HERE/"compute.cpp"])
    results=report["runs"]
    for r in range(args.rounds):
        for case in ("compute","storm"):
            row=json.loads(run(compute,case))
            if (row["timeout"] or not row["iterations"] or row["polls"] or
                    not row["interrupts"] or not row["same_thread"] or row["spares"]):
                raise RuntimeError(f"unexpected execution mode {case}: {row}")
            results.setdefault("auto/"+case,[]).append(row)
        offset=(r*4)%len(CASES)
        for mode,kind,n,cycles in CASES[offset:]+CASES[:offset]:
            key=f"{mode}/{kind}/{n}/{cycles}"
            row=json.loads(run(exe[mode],kind,n,cycles))
            stalled=mode=="legacy" and n>=5
            if (row["timeout"]!=stalled or row["done"]!=n*cycles or
                    row["entered"]!=(5 if stalled else n) or
                    (not stalled and not row["per_s"])):
                raise RuntimeError(f"wrong progress {key}: {row}")
            if mode!="legacy" and (row["spares"] or row["pending"] or row["cancelled"] or
                    row["submitted"]!=(2*n*cycles if kind=="tcp" else 0) or
                    row["waits"]!=(n if kind=="event" else 0)):
                raise RuntimeError(f"wrong I/O {key}: {row}")
            results.setdefault(key,[]).append(row)
            print(r+1,key,"timeout" if stalled else round(row["per_s"]),flush=True)
        args.report.write_text(json.dumps(report,indent=2)+"\n",encoding="utf8")
    report["medians"]={key:median(rows) for key,rows in {**report["builds"],**results}.items()}
    report["timeouts"]={key:sum(r["timeout"] for r in rows) for key,rows in results.items()}
    report["migration_median_ms"]=statistics.median(report["checks"]["migration_ms"])
    report["inputs"]={p.relative_to(CPP).as_posix():hashlib.sha256(p.read_bytes()).hexdigest()
                      for folder in ["preempt","src","include"] for p in sorted((CPP/folder).rglob("*"))
                      if p.suffix in (".hpp",".cpp",".inc",".py")}
    args.report.write_text(json.dumps(report,indent=2)+"\n",encoding="utf8")
    print(args.report)


if __name__=="__main__":
    main()
