"""Run both FTLC generations with one Rutis worker and zero spares."""
import argparse
import hashlib
import json
import os
import platform
import subprocess
import tempfile
from pathlib import Path
from unittest.mock import patch

from measure import CPP, HERE, OUT, command, compiler, measure, median

BIN = OUT/"extended"
MODES = ("previous", "extended")
# Each case runs in its own process. The blocking cases release resources
# on the owner thread after the service measurement, even on timeout.
STALL = {"pipe":64, "write":1, "rawpipe":8, "accept":1,
         "srw":64, "cs":16, "mutex":16, "sql":8}
CASES = {"idle":0, **STALL, "disk":1, "stream":1, "dns":1, "connect":1}


def build(src, name, mode="extended", *, sources=(), unwind=False, probe=False, cache=0, affine=(), foreign_mode="queued"):
    old = mode=="previous"
    cc = compiler(automatic=True,previous=old)
    exe = BIN/(name+".exe")
    cmd,env = command(cc,exe,src,list(sources),automatic=True,previous=old,
                      workers=1,spares=0,unwind=unwind,adaptive=mode=="adaptive",
                      dns_cache_ms=cache,affine=affine,foreign_mode=foreign_mode)
    if probe:
        cmd.insert(2,"-DRUTIS_FTLC_PROBE")
    with patch.dict(os.environ,env,clear=True):
        stats=measure(cmd)
    stats["exe_mib"]=exe.stat().st_size/2**20
    return exe,stats


def run(exe,*args):
    return subprocess.run([exe,*map(str,args)],check=True,timeout=25,
                          text=True,stdout=subprocess.PIPE).stdout.strip()


def verify(mode="extended",foreign_mode="queued"):
    checks={}
    specs=[
        ("extended",HERE/"extended_checks.cpp",10,["scratch"]),
        ("io",HERE/"io_checks.cpp",3,["scratch"]),
        ("async",CPP/"tests/async.cpp",10,[CPP/"tests/native-async.json"]),
        ("config",CPP/"tests/core.cpp",1,[CPP.parent/"specs/config-schema/cases.json"]),
        ("architecture",CPP/"tests/architecture.cpp",1,[]),
        ("promises",CPP/"tests/promises.cpp",1,[]),
        ("native",CPP/"examples/native/main.cpp",1,[]),
        ("unwind",HERE/"test.cpp",3,[]),
    ]
    for name,src,count,args in specs:
        exe,_=build(src,"verify-"+mode+"-"+name,mode,unwind=name=="unwind",foreign_mode=foreign_mode)
        with tempfile.TemporaryDirectory() as tmp:
            for i in range(count):
                text=run(exe,*([Path(tmp)/str(i)] if args==["scratch"] else args))
        checks[name]=dict(runs=count,last=text)
        print("PASS",name,count,text,flush=True)
    return checks


def validate(mode,kind,n,row):
    stalled=mode=="previous" and kind in STALL
    if (row["timeout"]!=stalled or row["done"]!=n or row["spares"] or
            row["entered"]!=(1 if stalled else n) or (not stalled and not row["per_s"])):
        raise RuntimeError(f"unexpected service progress {mode}/{kind}: {row}")
    if kind in ("disk","stream","dns","connect") and not row["iterations_s"]:
        raise RuntimeError(f"workload stopped {mode}/{kind}: {row}")
    if mode=="previous":
        return
    if row["dispatch_errors"] or (kind not in ("sql","rawpipe") and row["external"]):
        raise RuntimeError(f"foreign fallback {kind}: {row}")
    if kind in ("sql","rawpipe"):
        ok=row["external"]==n and row["queued"]==n-2
    elif kind in ("pipe","write","accept"):
        key={"pipe":"pipe_reads","write":"pipe_writes","accept":"accepts"}[kind]
        ok=row["pending"]==row["deferred"]==row[key]==n
    elif kind in ("srw","cs","mutex"):
        ok=row["lock_waits"]>=n
    elif kind=="disk":
        ok=row["reads"]==row["writes"]>0 and row["seeks"]==row["reads"]*2
    elif kind=="stream":
        ok=row["reads"]==row["writes"]>0 and row["seeks"]*32==row["reads"]
    elif kind=="dns":
        ok=row["lookups"]>0
    elif kind=="connect":
        ok=row["connects"]==row["accepts"]>0
    else:
        ok=True
    if not ok:
        raise RuntimeError(f"wrong adapter {kind}: {row}")


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rounds",type=int,default=3)
    parser.add_argument("--report",type=Path,default=OUT/"extended-measurements.json")
    args=parser.parse_args()
    if args.rounds<1:
        parser.error("rounds must be positive")
    BIN.mkdir(parents=True,exist_ok=True)
    args.report.parent.mkdir(parents=True,exist_ok=True)
    report=dict(platform=platform.platform(),logical=os.cpu_count(),rounds=args.rounds,
                cpu=os.environ.get("PROCESSOR_IDENTIFIER"),toolchain="FTLC 0.4.27 -O3 -j4 --cache=off",
                workers=1,spares=0,checks=verify(),builds={m:[] for m in MODES},runs={})
    apps={}
    for i in range(args.rounds):
        for mode in MODES[::(-1 if i%2 else 1)]:
            apps[mode],stats=build(HERE/"extended_bench.cpp","run-"+mode,mode)
            report["builds"][mode].append(stats)
            print("build",i+1,mode,round(stats["wall_ms"]),"ms",flush=True)
    long_query={m:build(HERE/"async_bench.cpp","compute-"+m,m,sources=[HERE/"compute.cpp"])[0]
                for m in MODES}
    runs=report["runs"]
    for i in range(args.rounds):
        kinds=list(CASES)+["sqlite","compute"]
        start=i*5%len(kinds)
        for j,kind in enumerate(kinds[start:]+kinds[:start]):
            for mode in MODES[::(-1 if (i+j)%2 else 1)]:
                if kind in ("sqlite","compute"):
                    row=json.loads(run(long_query[mode],kind))
                    stalls=kind=="sqlite" and mode=="previous"
                    if row["spares"] or row["timeout"]!=stalls or (not stalls and not row["per_s"]):
                        raise RuntimeError(f"wrong execution mode {kind}: {row}")
                    if kind=="compute" and (not row["interrupts"] or not row["iterations"] or row["polls"]):
                        raise RuntimeError(f"missing interrupts {mode}: {row}")
                else:
                    with tempfile.TemporaryDirectory() as tmp:
                        n=CASES[kind]
                        row=json.loads(run(apps[mode],kind,n,Path(tmp)/"scratch"))
                        validate(mode,kind,n,row)
                key=mode+"/"+kind
                runs.setdefault(key,[]).append(row)
                print(i+1,key,"timeout" if row["timeout"] else round(row["per_s"]),flush=True)
        args.report.write_text(json.dumps(report,indent=2)+"\n",encoding="utf8")
    report["medians"]={key:median(rows) for key,rows in {**report["builds"],**runs}.items()}
    report["timeouts"]={key:sum(bool(r["timeout"]) for r in rows) for key,rows in runs.items()}
    report["inputs"]={p.relative_to(CPP).as_posix():hashlib.sha256(p.read_bytes()).hexdigest()
                      for folder in ["preempt","src","include"] for p in sorted((CPP/folder).rglob("*"))
                      if p.suffix in (".hpp",".cpp",".inc",".py")}
    args.report.write_text(json.dumps(report,indent=2)+"\n",encoding="utf8")
    print(args.report)


if __name__=="__main__":
    main()
