"""Exercise an unmodified SQLite DLL with one statement and rare exclusive locks."""
import argparse
import json
import os
from pathlib import Path
import platform
import shutil
import statistics
import tempfile

from measure_adaptive import sha
from measure_extended import BIN, HERE, OUT, build, run


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rounds",type=int,default=5)
    parser.add_argument("--report",type=Path,default=OUT/"sqlite-spikes.json")
    args=parser.parse_args()
    if args.rounds<1:
        parser.error("rounds must be positive")
    BIN.mkdir(parents=True,exist_ok=True)
    args.report.parent.mkdir(parents=True,exist_ok=True)
    dll=Path(shutil.which("gcc") or "C:/msys64/ucrt64/bin/gcc.exe").parent/"libsqlite3-0.dll"
    if not dll.is_file():
        raise RuntimeError("Expected libsqlite3-0.dll beside the MinGW C compiler")
    os.environ["PATH"]=str(dll.parent)+os.pathsep+os.environ["PATH"]
    src=HERE/"sqlite_spikes.cpp"
    modes=("learn","guarded")
    rows={mode:[] for mode in modes}
    report=dict(platform=platform.platform(),logical=os.cpu_count(),workers=1,spares=0,
                flags="FTLC 0.4.27 -O3 -j4 --cache=off",rounds=args.rounds,
                sqlite_sha256=sha(dll),source_sha256=sha(src),runs=rows,builds={})
    apps={}
    for mode in modes:
        apps[mode],report["builds"][mode]=build(src,"sqlite-spikes-"+mode,"adaptive",foreign_mode=mode)
    for r in range(args.rounds):
        for mode in modes[::1 if r%2==0 else -1]:
            with tempfile.TemporaryDirectory() as tmp:
                row=json.loads(run(apps[mode],Path(tmp)/"test.db"))
            if (row["rows"]!=19996 or row["busy"]!=4 or row["spares"] or
                    row["direct"]+row["offloaded"]!=40000 or
                    row["step_direct"]+row["reset_direct"]!=row["direct"] or
                    (mode=="guarded" and row["direct"])):
                raise RuntimeError(f"wrong completions {mode}: {row}")
            for k in range(1,5):
                if row[f"inline_{k}"]+row[f"isolated_{k}"]!=1:
                    raise RuntimeError(f"wrong dispatch count {mode}: {row}")
                if (k>1 or mode=="guarded") and not row[f"isolated_{k}"]:
                    raise RuntimeError(f"missed isolation {mode}: {row}")
                if row[f"isolated_{k}"] and not row[f"during_{k}"]:
                    raise RuntimeError(f"no concurrent progress {mode}: {row}")
            rows[mode].append(row)
            print(r+1,mode,row["step_direct"],row["reset_direct"],row["first_us_1"],flush=True)
    report["medians"]={mode:{k:statistics.median(row[k] for row in samples)
                             for k in samples[0] if k!="sqlite"} for mode,samples in rows.items()}
    args.report.write_text(json.dumps(report,indent=2)+"\n",encoding="utf8")
    print(args.report)


if __name__=="__main__":
    main()
