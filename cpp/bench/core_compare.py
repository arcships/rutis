"""Windows developer build comparison. Only modify files in a new Git export."""
import argparse
import json
from pathlib import Path
import platform
import subprocess
import sys
import time

import psutil

ROOT = Path(__file__).resolve().parents[2]


def measure(cmd, cwd, log):
    start = time.perf_counter()
    peak = samples = 0
    print("+", subprocess.list2cmdline(list(map(str, cmd))), file=log, flush=True)
    with subprocess.Popen(cmd, cwd=cwd, stdout=log, stderr=subprocess.STDOUT) as p:
        proc = psutil.Process(p.pid)
        while p.poll() is None:
            rss = 0
            try:
                for child in [proc, *proc.children(recursive=True)]:
                    try:
                        rss += child.memory_info().rss
                    except psutil.Error:
                        pass
            except psutil.Error:
                pass
            peak = max(peak, rss)
            samples += 1
            time.sleep(.01)
        if p.returncode:
            raise SystemExit(f"{cmd[0]} failed, see {log.name}")
    return dict(ms=round(1000*(time.perf_counter()-start), 1),
                peak_tree_rss_mib=round(peak/2**20, 1), samples=samples)


def builds(work):
    subprocess.run(["git", "diff", "--cached", "--quiet", "HEAD", "--"], cwd=ROOT, check=True)
    work.mkdir(parents=True, exist_ok=False)
    subprocess.run(["git", "checkout-index", "-a", "--prefix="+work.as_posix()+"/"], cwd=ROOT, check=True)
    result = dict(platform=platform.platform(), psutil=psutil.__version__, jobs=4,
                  commit=subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip())
    variants = [
        ("rust", ["cargo","build","--locked","-p","rutis-ffi","-j4"],
         "crates/rutis/src/error.rs", "dependency not declared", "target/debug/rutis_ffi.dll"),
        ("cmake", ["cmake","--build","target/build","--target","rutis-host","--parallel","4"],
         "cpp/src/core.cpp", "native service queue full", "target/build/cpp/rutis-host.exe"),
        ("ftlc", [sys.executable,"-B","cpp/build_ftlc.py","-j","4"],
         "cpp/src/core.cpp", "native service queue full", "target/ftlc/bin/rutis-host.exe"),
    ]
    with (work/"build.log").open("w", encoding="utf8") as log:
        for key, cmd, path, marker, output in variants:
            data = result[key] = {}
            if key == "cmake":
                data["configure"] = measure(["cmake","-G","Ninja","-S",".","-B","target/build",
                                             "-DCMAKE_BUILD_TYPE=Debug","-DBUILD_TESTING=OFF"], work, log)
            data["clean"] = measure(cmd, work, log)
            src = work/path
            original = src.read_bytes()
            assert original.count(marker.encode()) == 1
            binary = work/output
            first = binary.stat().st_mtime_ns
            try:
                src.write_bytes(original.replace(marker.encode(), (marker+" (probe)").encode()))
                data["edit"] = measure(cmd, work, log)
                assert binary.stat().st_mtime_ns != first
            finally:
                src.write_bytes(original)
            measure(cmd, work, log)
            data["bytes"] = binary.stat().st_size
            print(key, data, flush=True)
            (work/"build.json").write_text(json.dumps(result, indent=2)+"\n", encoding="utf8")


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("work", type=Path, help="a new directory for the private export")
    args = ap.parse_args()
    if not __debug__:
        ap.error("assertions must be enabled")
    builds(args.work.resolve())
