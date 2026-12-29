"""Additional first-read, socket fan-out and optional external DNS checks."""
import argparse
import hashlib
import json
import tempfile
from pathlib import Path

from measure_extended import BIN, HERE, OUT, MODES, build, median, run


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dns",action="store_true",help="also resolve example.com once")
    parser.add_argument("--report",type=Path,default=OUT/"first-read-measurements.json")
    args=parser.parse_args()
    BIN.mkdir(parents=True,exist_ok=True)
    exe={m:build(HERE/"first_read.cpp","first-"+m,m)[0] for m in MODES}
    runs={m:[] for m in MODES}
    for i in range(3):
        for mode in MODES[::(-1 if i%2 else 1)]:
            dns=["--dns"] if args.dns and i==0 and mode=="extended" else []
            with tempfile.TemporaryDirectory(dir=BIN) as tmp:
                row=json.loads(run(exe[mode],Path(tmp)/"fixture.bin",*dns))
            if row["spares"] or not row["calls"]:
                raise RuntimeError(f"no concurrent service progress: {row}")
            runs[mode].append(row)
            print(i+1,mode,row,flush=True)
    extra={}
    fanout,_=build(HERE/"io_bench.cpp","verify-fanout")
    for kind,n,cycles in [("tcp",256,40),("event",128,1)]:
        row=json.loads(run(fanout,kind,n,cycles))
        if (row["timeout"] or row["spares"] or row["done"]!=n*cycles or row["pending"] or
                row["cancelled"] or row["entered"]!=n):
            raise RuntimeError(f"fan-out failed {kind}: {row}")
        extra[kind]=row
        print(kind,row["done"],flush=True)
    report=dict(workers=1,spares=0,rounds=3,read_mib=64,block_kib=64,runs=runs,
                medians={m:median(v) for m,v in runs.items()},fanout=extra,
                sha256={f:hashlib.sha256((HERE/f).read_bytes()).hexdigest()
                        for f in ("first_read.cpp","measure_first_read.py","io_bench.cpp")})
    args.report.parent.mkdir(parents=True,exist_ok=True)
    args.report.write_text(json.dumps(report,indent=2)+"\n",encoding="utf8")
    print(args.report)


if __name__=="__main__":
    main()
