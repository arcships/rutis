"""Compare synchronous calls, registered waits, and adaptive FTLC on Windows x64."""
import argparse
import hashlib
import json
import os
import platform
import shutil
import subprocess
import tempfile
import time
from pathlib import Path

from measure_extended import BIN, CPP, HERE, OUT, build, median, run, verify, validate

MODES=("previous","extended","adaptive")
ACTIVE=("idle","disk","stream","dns","connect","vendor_fast")
BLOCK=("vendor","sql")


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def vendor():
    gcc=shutil.which("gcc") or Path("C:/msys64/ucrt64/bin/gcc.exe")
    dll=Path(gcc).parent/"libsqlite3-0.dll"
    if not dll.exists():
        raise RuntimeError("Expected libsqlite3-0.dll beside the MinGW C compiler")
    os.environ["PATH"]=str(dll.parent)+os.pathsep+os.environ["PATH"]
    output=BIN/"rutis-fixture.dll"
    subprocess.run([gcc,"-O2","-shared",HERE/"vendor_probe.c","-o",output],check=True,timeout=60)
    return {"sqlite_sha256":sha(dll),"fixture_sha256":sha(output),
            "compiler":subprocess.check_output([gcc,"--version"],text=True).splitlines()[0]}


def case(exe,mode,kind,n):
    with tempfile.TemporaryDirectory(dir=BIN) as tmp:
        row=json.loads(run(exe,kind,n,Path(tmp)/"case.bin"))
    if kind not in (*BLOCK,"vendor_fast"):
        validate(mode,kind,n,row)
    else:
        isolated=mode=="adaptive"
        stalls=kind in BLOCK and not isolated
        if (row["timeout"]!=stalls or row["spares"] or row["done"]!=n
                or row["entered"]!=(1 if stalls else n) or row.get("dispatch_errors",0)
                or (not stalls and not row["per_s"])):
            raise RuntimeError(f"foreign progress {mode}/{kind}: {row}")
        if kind=="vendor" and row["different_thread"]!=(n if isolated else 0):
            raise RuntimeError(f"foreign thread identity {row}")
        if isolated:
            if not row["isolated"] or row["isolated"]!=row["external"]:
                raise RuntimeError(f"missed foreign dispatch {row}")
            if kind in BLOCK and (row["isolated"]!=n*(5 if kind=="vendor" else 1)
                                  or row["queued"]<n-2):
                raise RuntimeError(f"foreign queue {row}")
        elif row.get("isolated",0):
            raise RuntimeError(f"unexpected offload {row}")
    return row


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rounds",type=int,default=5)
    parser.add_argument("--report",type=Path,default=OUT/"adaptive-measurements.json")
    args=parser.parse_args()
    if args.rounds<1:
        parser.error("rounds must be positive")
    BIN.mkdir(exist_ok=True,parents=True)
    args.report.parent.mkdir(exist_ok=True,parents=True)
    checks={}
    report=dict(platform=platform.platform(),cpu=os.environ.get("PROCESSOR_IDENTIFIER"),
                logical=os.cpu_count(),workers=1,spares=0,rounds=args.rounds,
                build_flags="FTLC 0.4.27 -O3 -j4 --cache=off",
                vendor=vendor(),checks=checks,builds={k:[] for k in MODES},runs={})
    checks["regression"]=verify("adaptive")
    src=HERE/"extended_bench.cpp"
    cached=build(src,"cache","adaptive",probe=True,cache=100)[0]
    local=build(src,"affine","adaptive",probe=True,affine=["RUTIS-FIXTURE.DLL"])[0]
    checks["thread_bound"]=case(local,"local","vendor_fast",1)
    plain=build(src,"core-bench","adaptive")[0]
    for kind,n in [("pipe",64),("write",1),("rawpipe",8),("accept",1),("srw",64),
                   ("cs",16),("mutex",16),("sql",8)]:
        with tempfile.TemporaryDirectory(dir=BIN) as tmp:
            row=json.loads(run(plain,kind,n,Path(tmp)/"case.bin"))
        validate("adaptive",kind,n,row)
        checks["built_in_"+kind]=row
    fanout=build(HERE/"io_bench.cpp","fanout","adaptive")[0]
    for kind,n,cycles in [("tcp",256,40),("event",128,1)]:
        row=json.loads(run(fanout,kind,n,cycles))
        if row["timeout"] or row["spares"] or row["done"]!=n*cycles or row["pending"] or row["cancelled"]:
            raise RuntimeError(f"fan-out {kind}: {row}")
        checks[kind]=row
    apps={}
    first={m:build(HERE/"first_read.cpp","read-"+m,m)[0] for m in MODES}
    for r in range(args.rounds):
        for m in MODES[r%3:]+MODES[:r%3]:
            apps[m],stats=build(src,"perf-"+m,m,probe=True)
            report["builds"][m].append(stats)
            print("build",r+1,m,round(stats["wall_ms"]),flush=True)
    finish_rounds(report,args.report,apps,first,cached)


def wait_for_ports():
    # Each loopback socketpair consumes an ephemeral port after close. Keep
    # headroom on the host, without changing TCP behavior or OS settings.
    deadline=time.monotonic()+240
    while True:
        table=subprocess.check_output(["netstat","-an","-p","tcp"])
        count=sum(b"127.0.0.1:" in line and b"TIME_WAIT" in line for line in table.splitlines())
        if count<9000:
            return count
        if time.monotonic()>=deadline:
            raise RuntimeError("loopback port pressure persists")
        print("waiting for loopback ports",count,flush=True)
        time.sleep(5)


def finish_rounds(report,path,apps,first,cached):
    completed=len(report["runs"].get("adaptive/idle",[]))
    if any(len(v)!=completed for v in report["runs"].values()):
        raise RuntimeError("incomplete round in report")
    runs=report["runs"]
    for r in range(completed,report["rounds"]):
        for j,k in enumerate((*ACTIVE,*BLOCK,"first")):
            start=(j+r)%3
            for m in MODES[start:]+MODES[:start]:
                if k=="connect":
                    report.setdefault("port_samples",[]).append(dict(
                        round=r+1,mode=m,time_wait=wait_for_ports()))
                if k=="first":
                    with tempfile.TemporaryDirectory(dir=BIN) as tmp:
                        row=json.loads(run(first[m],Path(tmp)/"read.bin"))
                    if (row["spares"] or not row["calls"] or
                            (m=="adaptive" and not row["event_reuses"])):
                        raise RuntimeError(f"read progress {row}")
                else:
                    row=case(apps[m],m,k,8 if k in BLOCK else int(k!="idle"))
                    if k=="dns" and row.get("cache_hits",0):
                        raise RuntimeError("unexpected DNS cache")
                runs.setdefault(m+"/"+k,[]).append(row)
                print(r+1,m,k,"timeout" if row.get("timeout") else round(row["p99_us"],1),flush=True)
        row=case(cached,"adaptive","dns",1)
        if not 0<row["cache_hits"]<row["lookups"]-1:
            raise RuntimeError(f"cache hit or expiry missing: {row}")
        runs.setdefault("cached/dns",[]).append(row)
        path.write_text(json.dumps(report,indent=2)+"\n",encoding="utf8")
    report["medians"]={k:median(v) for k,v in {**report["builds"],**runs}.items()}
    report["timeouts"]={k:sum(row.get("timeout",False) for row in rows) for k,rows in runs.items()}
    report["inputs"]={p.relative_to(CPP).as_posix():sha(p)
                      for folder in ["preempt","src","include"] for p in sorted((CPP/folder).rglob("*"))
                      if p.suffix in (".hpp",".cpp",".inc",".c",".py")}
    path.write_text(json.dumps(report,indent=2)+"\n",encoding="utf8")
    print(path)


if __name__=="__main__":
    main()
