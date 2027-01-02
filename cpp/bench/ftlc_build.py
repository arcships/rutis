"""Time a complete Windows FTLC process, including link, and verify every PE."""
import argparse
import ctypes as ct
from ctypes import wintypes as win
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

if os.name != "nt":
    raise SystemExit("This benchmark reads Windows process counters. Use build_ftlc.py for portable builds.")
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import build_ftlc


class Counters(ct.Structure):
    _fields_ = [("size", win.DWORD), ("faults", win.DWORD)] + [
        (name, ct.c_size_t) for name in ("peak_ws", "ws", "peak_paged", "paged",
                                       "peak_nonpaged", "nonpaged", "commit", "peak_commit", "private")]


kernel = ct.WinDLL("kernel32", use_last_error=True)
memory = kernel.K32GetProcessMemoryInfo
memory.argtypes = [win.HANDLE, ct.POINTER(Counters), win.DWORD]
times = kernel.GetProcessTimes
times.argtypes = [win.HANDLE] + [ct.POINTER(ct.c_ulonglong)] * 4
wait = kernel.WaitForSingleObject
wait.argtypes = [win.HANDLE, win.DWORD]
wait.restype = win.DWORD


def measure(cmd, *, cwd=None):
    counters = Counters()
    counters.size = ct.sizeof(counters)
    peak_ws = peak_commit = 0
    start = time.perf_counter_ns()
    with subprocess.Popen(cmd, cwd=cwd) as p:
        handle = win.HANDLE(int(p._handle))
        while True:
            if memory(handle, ct.byref(counters), counters.size):
                peak_ws = max(peak_ws, counters.peak_ws)
                peak_commit = max(peak_commit, counters.peak_commit)
            state = wait(handle, 1)
            if state == 0:
                break
            if state != 258:
                raise ct.WinError(ct.get_last_error())
        elapsed = (time.perf_counter_ns() - start) / 1e6
        if p.wait():
            raise RuntimeError(f"compiler failed with {p.returncode}")
        data = [ct.c_ulonglong() for _ in range(4)]
        if not times(handle, *map(ct.byref, data)):
            raise ct.WinError(ct.get_last_error())
        if not peak_ws or not peak_commit:
            raise RuntimeError("no process memory readings")
    return dict(wall_ms=elapsed, cpu_ms=(data[2].value + data[3].value)/10000,
                working_set_mib=peak_ws/2**20, commit_mib=peak_commit/2**20)


def verify(exe, config, marker):
    start = time.perf_counter_ns()
    proc = subprocess.run([exe, "invoke", "absent.get", "[]", config], capture_output=True,
                          text=True, timeout=20)
    if proc.returncode != 1 or marker not in proc.stderr:
        raise RuntimeError(f"wrong executable: {proc.returncode} {proc.stdout} {proc.stderr}")
    return (time.perf_counter_ns()-start)/1e6


def summarize(samples):
    result = {}
    for key in samples[0]:
        values = sorted(s[key] for s in samples)
        result[key] = dict(median=round(statistics.median(values), 3),
                           p95=round(values[math.ceil(0.95*len(values))-1], 3),
                           max=round(values[-1], 3))
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", default=os.environ.get("FTLC"))
    parser.add_argument("--source", type=Path, default=build_ftlc.HERE)
    parser.add_argument("--extra-include", type=Path, help="for the old JSON-dependent tree")
    parser.add_argument("--out", type=Path, default=build_ftlc.DEFAULT / "results.json")
    parser.add_argument("--runs", type=int, default=21)
    parser.add_argument("--release", action="store_true")
    parser.add_argument("-j", type=int, default=build_ftlc.JOBS)
    args = parser.parse_args()
    if args.runs < 1:
        parser.error("use at least one measurement")
    args.out.parent.mkdir(parents=True, exist_ok=True)
    cc = build_ftlc.compiler(args.compiler)
    opt = "-O3" if args.release else "-O0"
    version = subprocess.check_output([cc, "--version"], text=True, stderr=subprocess.STDOUT)
    report = dict(compiler=version.splitlines()[0], sha256=hashlib.sha256(Path(cc).read_bytes()).hexdigest(),
                  os=platform.platform(), opt=opt, jobs=args.j or "default", cache=False, runs=args.runs)
    with tempfile.TemporaryDirectory(dir=args.out.parent.resolve(), prefix="build-") as tmp:
        root = Path(tmp)
        tree = root/"cpp"
        for folder in ("src", "include"):
            shutil.copytree(args.source/folder, tree/folder)
        report["sources"] = {p.relative_to(tree).as_posix(): hashlib.sha256(p.read_bytes()).hexdigest()
                             for p in sorted(tree.rglob("*")) if p.is_file()}
        config = root/"empty.json"
        config.write_text('{"rows":[]}', encoding="utf-8")
        core = tree/"src/core.cpp"
        original = core.read_bytes()
        literal = b'" is not available"'
        if original.count(literal) != 1:
            raise RuntimeError("expected one unavailable-service diagnostic in Core::Impl::call")
        exe = root/"rutis-host.exe"
        cmd = build_ftlc.command(cc, tree, exe, opt=opt, jobs=args.j)
        if args.extra_include:
            cmd.insert(1, "-I"+args.extra_include.resolve().as_posix())
        samples = {"full": [], "edit": []}
        # The first pair is kept separately. For each full build remove only
        # the executable created in this temporary tree. Each edit replaces it.
        for i in range(args.runs + 1):
            for mode in ("full", "edit"):
                marker = "service absent is not available"
                contents = original
                if mode == "full":
                    exe.unlink(missing_ok=True)
                else:
                    suffix = f" trial-{i:04d}"
                    contents = original.replace(literal, literal[:-1]+suffix.encode()+b'"')
                    marker += suffix
                core.write_bytes(contents)
                stats = measure(cmd)
                stats["bytes"] = exe.stat().st_size
                stats["probe_ms"] = verify(exe, config, marker)
                stats["build_and_probe_ms"] = stats["wall_ms"] + stats["probe_ms"]
                if i == 0:
                    report.setdefault("first", {})[mode] = stats
                else:
                    samples[mode].append(stats)
        report["summary"] = {mode: summarize(rows) for mode, rows in samples.items()}
        report["samples"] = samples
        report["targets"] = dict(full_ms=2000, edit_ms=200, memory_mib=500)
        for mode, limit in [("full", 2000), ("edit", 200)]:
            report[mode+"_within_limits"] = sum(s["wall_ms"] < limit and
                max(s["working_set_mib"], s["commit_mib"]) < 500 for s in samples[mode])
    args.out.write_text(json.dumps(report, indent=2), encoding="utf-8")
    print(json.dumps(report["summary"], indent=2))
    print("Within limits", report["full_within_limits"], report["edit_within_limits"], "of", args.runs)


if __name__ == "__main__":
    main()
