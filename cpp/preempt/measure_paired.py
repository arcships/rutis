"""Recheck the existing control and adaptive binaries, recording host CPU load."""
import ctypes as ct
import json
import os
import tempfile
import time
from pathlib import Path

from measure_adaptive import BIN, OUT, case, median, run, sha, wait_for_ports


def cpu():
    idle,kernel,user=ct.c_uint64(),ct.c_uint64(),ct.c_uint64()
    if not ct.windll.kernel32.GetSystemTimes(ct.byref(idle),ct.byref(kernel),ct.byref(user)):
        raise ct.WinError()
    return idle.value,kernel.value+user.value


def usage(start):
    end=cpu()
    return round(100*(1-(end[0]-start[0])/(end[1]-start[1])),1)


def main():
    os.environ["PATH"]+=os.pathsep+"C:/msys64/ucrt64/bin"
    report=dict(workers=1,spares=0,rounds=3,runs={},binaries={},idle_probe_pct=[],ports=[])
    modes=("previous","adaptive")
    for prefix in ("perf","read"):
        for m in modes:
            binary=BIN/f"{prefix}-{m}.exe"
            report["binaries"][binary.name]=sha(binary)
    for i in range(3):
        start=cpu()
        time.sleep(.5)
        report["idle_probe_pct"].append(usage(start))
        for k in ("disk","stream","dns","first","idle","connect"):
            for m in modes[::(-1 if i%2 else 1)]:
                if k=="connect":
                    report["ports"].append(wait_for_ports())
                start=cpu()
                if k=="first":
                    with tempfile.TemporaryDirectory(dir=BIN) as tmp:
                        row=json.loads(run(BIN/f"read-{m}.exe",Path(tmp)/"read.bin"))
                else:
                    row=case(BIN/f"perf-{m}.exe",m,k,int(k!="idle"))
                row["machine_load_pct"]=usage(start)
                report["runs"].setdefault(m+"/"+k,[]).append(row)
                print(i+1,k,m,row["machine_load_pct"],round(row["p99_us"],1),flush=True)
        report["medians"]={k:median(v) for k,v in report["runs"].items()}
        (OUT/"adaptive-paired.json").write_text(json.dumps(report,indent=2)+"\n",encoding="utf8")


if __name__=="__main__":
    main()
