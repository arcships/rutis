"""Trace the original edit/invoke benchmark on Windows, using QPC in both processes."""
import argparse
import ctypes as ct
import hashlib
import json
from pathlib import Path
import platform
import shutil
import subprocess
import tempfile
import time

from ftlc_build import build_ftlc, measure, summarize, times, win

clock = time.perf_counter_ns


def instrument(main):
    # FTLC's Windows CLOCK_MONOTONIC and CPython perf_counter use the same QPC epoch.
    text = main.read_text(encoding="utf-8")
    for old, replacement in [
        ("int main(int argc, char** argv) {", """
#include <time.h>
#include <cstdio>
static long long stamp() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec*1000000000LL + ts.tv_nsec;
}
int main(int argc, char** argv) {
    const auto enter=stamp();
    long long parsed=0, made=0, loaded=0;
"""),
        ("        Host host(std::move(plugins));", "        parsed=stamp();\n        Host host(std::move(plugins));\n        made=stamp();"),
        ("            auto result = invoke(host,", "            loaded=stamp();\n            auto result = invoke(host,"),
        ("        return 1;\n    }\n}", """
        std::fprintf(stderr,"QPC %lld %lld %lld %lld %lld\\n",enter,parsed,made,loaded,stamp());
        return 1;
    }
}""")]:
        if text.count(old) != 1:
            raise RuntimeError(f"main.cpp changed near {old!r}")
        text = text.replace(old, replacement)
    main.write_bytes(text.encode())


def invoke(exe, config, marker):
    start = clock()
    with subprocess.Popen([exe, "invoke", "absent.get", "[]", config],
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE) as proc:
        opened = clock()
        try:
            out, err = proc.communicate(timeout=20)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.communicate()
            raise
        end = clock()
        data = [ct.c_ulonglong() for _ in range(4)]
        if not times(win.HANDLE(int(proc._handle)), *map(ct.byref, data)):
            raise ct.WinError(ct.get_last_error())
    lines = err.decode().splitlines()
    if (proc.returncode != 1 or out or len(lines) != 2 or
            lines[0] != "rutis-host: service absent is not available " + marker or
            not lines[1].startswith("QPC ")):
        raise RuntimeError((proc.returncode, out, err))
    points = [start, *map(int, lines[1].split()[1:]), end]
    if points != sorted(points) or len(points) != 7:
        raise RuntimeError(f"invalid clock measurement: {points}")
    stages = ["before_main", "parse_args", "make_host", "load", "call_unwind_report", "exit_and_collect"]
    row = {k+"_ms": (b-a)/1e6 for k, a, b in zip(stages, points, points[1:])}
    # Popen can return after main has started. These metrics overlap the stages above.
    row.update(popen_ms=(opened-start)/1e6, probe_ms=(end-start)/1e6,
               main_ms=(points[-2]-points[1])/1e6, cpu_ms=(data[2].value+data[3].value)/10000)
    return row


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--runs", type=int, default=21)
    cli.add_argument("--compiler")
    cli.add_argument("--out", type=Path, default=build_ftlc.DEFAULT/"measurements/startup.json")
    args = cli.parse_args()
    if args.runs < 1:
        cli.error("runs must be positive")
    args.out.parent.mkdir(parents=True, exist_ok=True)
    cc = build_ftlc.compiler(args.compiler)
    samples = {"build": [], "fresh": [], "repeat": [], "iteration": []}
    report = dict(runs=args.runs, os=platform.platform(), compiler_sha256=hashlib.sha256(Path(cc).read_bytes()).hexdigest(),
                  flags="-O0 -j4 --cache=off", first={}, samples=samples)
    with tempfile.TemporaryDirectory(dir=args.out.parent.resolve(), prefix="trace-") as tmp:
        root = Path(tmp)
        for folder in ["src", "include"]:
            shutil.copytree(build_ftlc.HERE/folder, root/folder)
        instrument(root/"src/main.cpp")
        core = root/"src/core.cpp"
        original = core.read_bytes()
        literal = b'" is not available"'
        if original.count(literal) != 1:
            raise RuntimeError("unavailable service diagnostic changed")
        config = root/"empty.json"
        config.write_text('{"rows":[]}', encoding="utf-8")
        exe = root/"rutis-host.exe"
        cmd = build_ftlc.command(cc, root, exe)
        for i in range(args.runs+1):
            # Preserve the previous full-build/edited-build pairing.
            exe.unlink(missing_ok=True)
            core.write_bytes(original)
            measure(cmd)
            subprocess.run([exe, "--version"], check=True, capture_output=True, timeout=20)
            marker = f"trial-{i:04d}"
            start = clock()
            core.write_bytes(original.replace(literal, literal[:-1]+b" "+marker.encode()+b'"'))
            wrote = clock()
            build = measure(cmd)
            fresh = invoke(exe, config, marker)
            total = (clock()-start)/1e6
            repeat = invoke(exe, config, marker)
            iteration = dict(write_ms=(wrote-start)/1e6, total_ms=total,
                             build_and_probe_ms=build["wall_ms"]+fresh["probe_ms"],
                             before_main_pct=100*fresh["before_main_ms"]/fresh["probe_ms"])
            for name, row in zip(samples, [build, fresh, repeat, iteration]):
                if i:
                    samples[name].append(row)
                else:
                    report["first"][name] = row
    report["summary"] = {name: summarize(rows) for name, rows in samples.items()}
    args.out.write_text(json.dumps(report, indent=2), encoding="utf-8")
    print(json.dumps(report["summary"]))


if __name__ == "__main__":
    main()
