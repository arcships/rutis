"""Regress and compare polling and asynchronous FTLC builds with the same Rutis Core."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import subprocess
from unittest.mock import patch

from measure import CPP, HERE, OUT, command, compiler, measure, median

MODES = {"polling": (1, 0), "interrupt": (1, 0), "pool": (1, 4), "parallel": (4, 0)}
CASES = {
    "polling": "idle poll compute sleep mutex sqlite event srw",
    "interrupt": "idle poll compute sleep mutex storm",
    "pool": "sqlite event srw events4 saturated",
    "parallel": "storm",
}


def compile_bench(mode, exe):
    async_mode = mode != "polling"
    workers, spares = MODES[mode]
    src, leaf = HERE/"async_bench.cpp", HERE/"compute.cpp"
    cmd, env = command(compiler(async_mode=async_mode), exe, src, [src], workers=workers,
                       async_mode=async_mode, spares=spares, compute=[leaf] if async_mode else [])
    if not async_mode:
        # The identical leaf in the control has neither a poll nor an interrupt map.
        cmd.insert(-3, leaf.as_posix())
    with patch.dict(os.environ, env, clear=True):
        data = measure(cmd)
    data["exe_mib"] = exe.stat().st_size / 2**20
    return data


def verify(out, repeats):
    cc = compiler(async_mode=True)
    migrations = []
    for src, workers, spares in [(HERE/"test.cpp", 1, 0), (HERE/"test.cpp", 4, 0),
                                 (CPP/"tests/async.cpp", 1, 1), (HERE/"migration.cpp", 1, 1)]:
        exe = out/(src.stem+str(workers)+".exe")
        cmd, env = command(cc, exe, src, [src], workers=workers, async_mode=True, spares=spares,
                           unwind=src.name=="test.cpp")
        subprocess.run(cmd, env=env, check=True, timeout=120)
        args = [exe, CPP/"tests/native-async.json"] if src.name=="async.cpp" else [exe]
        for _ in range(repeats if src.name=="migration.cpp" else 1):
            result = subprocess.run(args, text=True, stdout=subprocess.PIPE, check=True, timeout=18)
            if src.name=="migration.cpp":
                match = re.search(r"migrated (\d+) -> (\d+) in ([\d.]+) ms", result.stdout)
                if not match or match[1]==match[2]:
                    raise RuntimeError(result.stdout)
                migrations.append(float(match[3]))
            else:
                print(result.stdout.strip() or "PASS "+src.name, flush=True)
    print(f"PASS {len(migrations)} cross-thread resumes with rethrow and affinity checks", flush=True)
    return migrations


def check(mode, case, row):
    timeout = ((mode=="polling" and case in ("compute","mutex","sqlite","event","srw"))
               or case=="saturated")
    if timeout != row["timeout"] or (not timeout and not row["calls"]):
        raise RuntimeError(f"unexpected progress for {mode}/{case}: {row}")
    if mode=="polling":
        return
    expected = 4 if case in ("events4","saturated") else int(mode=="pool")
    if row["spares"] != expected:
        raise RuntimeError(f"worker budget violation: {row}")
    if case in ("compute","storm"):
        if not row["interrupts"] or row["polls"] or not row["iterations"]:
            raise RuntimeError(f"interrupts required: {row}")
    elif row["interrupts"]:
        raise RuntimeError(f"unexpected interrupt outside compute: {row}")
    if mode=="interrupt" and case!="idle" and not row["same_thread"]:
        raise RuntimeError(f"worker identity changed: {row}")
    if case=="mutex" and not row["lock_waits"]:
        raise RuntimeError(f"lock did not park: {row}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rounds", type=int, default=3)
    parser.add_argument("--report", type=Path, default=OUT/"async-measurements.json")
    opt = parser.parse_args()
    if opt.rounds<1:
        parser.error("rounds must be positive")
    out = OUT/"async"
    out.mkdir(exist_ok=True, parents=True)
    opt.report.parent.mkdir(exist_ok=True, parents=True)
    report = dict(cpu=os.environ.get("PROCESSOR_IDENTIFIER"), logical=os.cpu_count(),
                  platform=platform.platform(), toolchain="FTLC 0.4.27 -O3 -j4 --cache=off",
                  quantum_us=250, compensation_ms=6, modes_workers_spares=MODES, rounds=opt.rounds,
                  builds={k:[] for k in MODES}, runs={}, migration_ms=verify(out, 30))
    modes = list(MODES)
    exe = {k:out/("bench-"+k+".exe") for k in modes}
    for i in range(opt.rounds):
        order = i % len(modes)
        for mode in modes[order:]+modes[:order]:
            data = compile_bench(mode,exe[mode])
            report["builds"][mode].append(data)
            print(i+1,mode,round(data["wall_ms"]),"ms",flush=True)
    pairs = [(k,c) for k in modes for c in CASES[k].split()]
    for i in range(opt.rounds):
        order = (i*7) % len(pairs)
        for mode,case in pairs[order:]+pairs[:order]:
            proc = subprocess.run([exe[mode],case],text=True,stdout=subprocess.PIPE,check=True,timeout=15)
            row = json.loads(proc.stdout)
            check(mode,case,row)
            key = f"{mode}/{case}"
            report["runs"].setdefault(key,[]).append(row)
            print(i+1,key,"timeout" if row["timeout"] else round(row["per_s"]),flush=True)
        opt.report.write_text(json.dumps(report,indent=2)+"\n",encoding="utf8")
    report["medians"] = {k:median(rows) for k,rows in {**report["builds"],**report["runs"]}.items()}
    report["timeouts"] = {k:sum(r["timeout"] for r in v) for k,v in report["runs"].items()}
    report["inputs"] = {p.relative_to(CPP).as_posix():hashlib.sha256(p.read_bytes()).hexdigest()
                        for folder in ["preempt","src","include"] for p in sorted((CPP/folder).rglob("*"))
                        if p.suffix in (".cpp",".hpp",".py",".inc")}
    opt.report.write_text(json.dumps(report,indent=2)+"\n",encoding="utf8")
    print(opt.report)


if __name__=="__main__":
    main()
