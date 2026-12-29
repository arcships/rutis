"""Exercise the same opaque import through rare, DLL-selected blocking calls."""
import argparse
import json
import os
from pathlib import Path
import platform
import shutil
import tempfile
import statistics
import subprocess
from unittest.mock import patch

from measure import CPP, HERE, OUT, compiler, command, median, measure
from measure_adaptive import sha, vendor
from measure_extended import run, verify

BIN=OUT/"learn"
MODES=("direct","queued","learn","guarded")


def build(mode):
    exe=BIN/(mode+".exe")
    cmd,env=command(compiler(automatic=True),exe,HERE/"extended_bench.cpp",[],
                    automatic=True,workers=1,spares=0,
                    foreign_mode="learn" if mode=="direct" else mode,
                    affine=("rutis-fixture.dll",) if mode=="direct" else ())
    cmd[2:2]=["-DRUTIS_FTLC_PROBE","-DRUTIS_FTLC_LEARN_BENCH"]
    with patch.dict(os.environ,env,clear=True):
        row=measure(cmd)
    row["exe_mib"]=exe.stat().st_size/2**20
    return exe,row


def trial(exe,mode,kind,seed):
    row=json.loads(run(exe,kind,seed,"unused"))
    if row["calls"]!=50000 or row["spares"] or row.get("submit_errors",0):
        raise RuntimeError(f"wrong execution {mode}/{kind}: {row}")
    total=50000+(128 if kind=="aliases" else 0)
    if mode!="direct" and row.get("direct",0)+row["offloaded"]!=total:
        raise RuntimeError(f"lost or replayed calls: {row}")
    for i in range(4):
        inline=row[f"inline_{i}"]
        progress=row[f"during_{i}"]
        if mode=="direct" and not inline:
            raise RuntimeError("direct control left the lane")
        if mode in ("queued","guarded") or (mode=="learn" and (i or kind=="cold")):
            if inline or not progress:
                raise RuntimeError(f"blocked peer {mode}/{kind}: {row}")
        if mode in ("learn","guarded") and row[f"after_{i}"]:
            raise RuntimeError(f"failed to quarantine {row}")
    if mode in ("learn","guarded"):
        if not row["quarantined"] or row["slow"]<4 or not row["handoffs"]:
            raise RuntimeError(f"missing classification or reuse: {row}")
        if mode=="guarded" and row["direct"]:
            raise RuntimeError("unguarded call")
        if kind=="aliases" and mode=="learn" and row["promoted"]!=2:
            raise RuntimeError(f"profiles leaked across exports: {row}")
    return row


def fast(exe,mode):
    row=json.loads(run(exe,"vendor_fast",1,"unused"))
    if (row["timeout"] or row["spares"] or row["dispatch_errors"] or
            not row["iterations_s"] or not row["mixed_iterations_s"]):
        raise RuntimeError(f"fast call failed {mode}: {row}")
    if mode=="learn" and not row["direct"]:
        raise RuntimeError(f"no fast path {row}")
    if mode=="guarded" and (row["direct"] or not row["handoffs"]):
        raise RuntimeError(f"missing guarded handoffs {row}")
    return row


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rounds",type=int,default=5)
    parser.add_argument("--report",type=Path,default=OUT/"learning-measurements.json")
    args=parser.parse_args()
    if args.rounds<1:
        parser.error("rounds must be positive")
    BIN.mkdir(parents=True,exist_ok=True)
    args.report.parent.mkdir(parents=True,exist_ok=True)
    (OUT/"extended").mkdir(parents=True,exist_ok=True)
    fixture=vendor()
    shutil.copyfile(OUT/"extended/rutis-fixture.dll",BIN/"rutis-fixture.dll")
    checks={}
    report=dict(platform=platform.platform(),logical=os.cpu_count(),cpu=os.environ.get("PROCESSOR_IDENTIFIER"),
                workers=1,spares=0,flags="FTLC 0.4.27 -O3 -j4 --cache=off",
                rounds=args.rounds,vendor=fixture,checks=checks,builds={m:[] for m in MODES},runs={})
    apps={}
    for r in range(args.rounds):
        offset=r%len(MODES)
        for mode in MODES[offset:]+MODES[:offset]:
            apps[mode],row=build(mode)
            report["builds"][mode].append(row)
            print("build",r+1,mode,round(row["wall_ms"]),flush=True)
    runs=report["runs"]
    for r in range(args.rounds):
        seed=311+r*1139
        offset=r%len(MODES)
        sites=None
        for mode in MODES[offset:]+MODES[:offset]:
            row=trial(apps[mode],mode,"rare",seed)
            current=[row[f"at_{i}"] for i in range(4)]
            if sites is not None and current!=sites:
                raise RuntimeError("opaque call positions differ")
            sites=current
            runs.setdefault(mode+"/rare",[]).append(row)
            ft=fast(apps[mode],mode)
            runs.setdefault(mode+"/fast",[]).append(ft)
            print(r+1,mode,round(ft["iterations_s"]),[round(row[f"first_us_{i}"]) for i in range(4)],flush=True)
        args.report.write_text(json.dumps(report,indent=2)+"\n",encoding="utf8")
    for mode in ("learn","guarded"):
        for kind in ("aliases","cold"):
            checks[mode+"/"+kind]=trial(apps[mode],mode,kind,77)
        for kind in ("vendor","sql"):
            with tempfile.TemporaryDirectory(dir=BIN) as tmp:
                row=json.loads(run(apps[mode],kind,8,Path(tmp)/"fixture.db"))
            if (row["timeout"] or row["spares"] or row["entered"]!=8 or row["done"]!=8
                    or row["queued"]<6 or row["dispatch_errors"] or
                    (kind=="vendor" and row["different_thread"]!=8)):
                raise RuntimeError(f"saturation failure: {row}")
            checks[mode+"/"+kind]=row
    checks["regression"]=verify("adaptive",foreign_mode="learn")
    report["medians"]={k:median(v) for k,v in {**report["builds"],**runs}.items()}
    report["later_median_us"]={m:statistics.median(row[f"first_us_{i}"]
        for row in runs[m+"/rare"] for i in range(1,4)) for m in MODES}
    report["inputs"]={p.relative_to(CPP).as_posix():sha(p)
                      for folder in ["preempt","src","include"] for p in sorted((CPP/folder).rglob("*"))
                      if p.suffix in (".hpp",".cpp",".inc",".c",".h",".py")}
    args.report.write_text(json.dumps(report,indent=2)+"\n",encoding="utf8")
    print(args.report)


if __name__=="__main__":
    main()
