"""Compare the stock and patched FTLC on identical, isolated Core workloads."""
import argparse
import hashlib
import json
import os
import platform
import statistics
import subprocess
import sys
from unittest.mock import patch
from pathlib import Path

from build import command, compiler, build_ftlc, OUT, HERE, CPP

sys.path.insert(0, str(CPP/"bench"))
from ftlc_build import measure

CASES = [
    ("stock",0,0), ("fibers",0,0), ("stock",16,0), ("threads4",16,0),
    ("fibers",16,0), ("stock",80,0), ("threads4",80,0),
    ("fibers",80,0), ("fibers",80,1),
]


def median(rows):
    return {key: round(statistics.median(r[key] for r in rows), 4)
            for key in rows[0] if all(key in row for row in rows) and not isinstance(rows[0][key], bool)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rounds", type=int, default=5)
    parser.add_argument("--report", type=Path, default=OUT/"measurements.json")
    opt = parser.parse_args()
    if opt.rounds < 1:
        parser.error("rounds must be positive")
    cc = compiler()
    original = build_ftlc.compiler()
    modes = ["stock","threads4","fibers"]
    exe = {mode: OUT/("bench-"+mode+".exe") for mode in modes}
    report = dict(cpu=os.environ.get("PROCESSOR_IDENTIFIER"), logical=os.cpu_count(),
                  platform=platform.platform(), toolchain="FTLC 0.4.27 -O3 -j4 --cache=off",
                  quantum_us=250, rounds=opt.rounds, builds={k:[] for k in modes}, runs={})
    info = report["runs"]
    for i in range(opt.rounds):
        for k in modes[i%3:]+modes[:i%3]:
            cmd,env=command(cc if k=="fibers" else original,exe[k],HERE/"bench.cpp",
                            [HERE/"workload.cpp"],fibers=k=="fibers",unwind=True,
                            thread_limit=4 if k=="threads4" else 64)
            with patch.dict(os.environ,env,clear=True):
                data=measure(cmd)
            data["exe_mib"]=exe[k].stat().st_size/2**20
            report["builds"][k].append(data)
        print("build round",i+1,flush=True)
    checksum=None
    for i in range(opt.rounds):
        order=CASES[i*2%len(CASES):]+CASES[:i*2%len(CASES)]
        for mode,n,quota in order:
            minimum=min(n,64 if mode=="stock" else 4) if mode!="fibers" else n
            proc=subprocess.run([exe[mode],str(n),str(minimum),str(quota)],timeout=18,
                                stdout=subprocess.PIPE,text=True,check=True,
                                creationflags=subprocess.BELOW_NORMAL_PRIORITY_CLASS)
            data=json.loads(proc.stdout)
            if not n:
                if checksum is None: checksum=data["checksum"]
                if data["checksum"]!=checksum: raise RuntimeError("compute result mismatch")
            if mode=="fibers" and (data["timeout"] or data["workers"]>4 or data["cleaned"]!=n or
                                   (n and not data["preemptions_per_s"])):
                raise RuntimeError(f"lost progress: {data}")
            key=f"{mode}/{n}/{quota}"
            info.setdefault(key,[]).append(data)
            print(i+1,key,data["workers"],data["entered"],round(data["per_s"]),flush=True)
        opt.report.parent.mkdir(parents=True,exist_ok=True)
        opt.report.write_text(json.dumps(report,indent=2)+"\n",encoding="utf8")
    report["medians"]={k:median(rows) for k,rows in {**report["builds"],**info}.items()}
    report["timeouts"]={k:sum(r["timeout"] for r in rows) for k,rows in info.items()}
    report["inputs"]={p.relative_to(CPP).as_posix():hashlib.sha256(p.read_bytes()).hexdigest()
                      for folder in ["preempt","src","include"] for p in sorted((CPP/folder).rglob("*"))
                      if p.suffix in (".cpp",".hpp",".py",".inc")}
    opt.report.write_text(json.dumps(report,indent=2)+"\n",encoding="utf8")
    print(opt.report)


if __name__ == "__main__":
    main()
