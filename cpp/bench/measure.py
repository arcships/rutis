"""Compare two standalone Rutis C++ trees with the same compiler and driver."""
import argparse
import json
import math
import os
from pathlib import Path
import shutil
import statistics
import subprocess as sp
import sys
import tempfile
import threading
import time

import psutil


class Monitor:
    """Sample the sum of simultaneous working sets. Shared pages may count twice."""
    def __init__(self, process):
        self.root = psutil.Process(process.pid)
        self.stop = threading.Event()
        self.samples = []
        self.cpu = {}
        self.thread = threading.Thread(target=self.loop)
        self.thread.start()

    def loop(self):
        while not self.stop.is_set():
            try:
                processes = [self.root] + self.root.children(recursive=True)
                rss = []
                for p in processes:
                    try:
                        with p.oneshot():
                            rss.append(p.memory_info().rss)
                            cpu = p.cpu_times()
                            self.cpu[p.pid] = cpu.user + cpu.system
                    except psutil.Error:
                        pass
                if rss:
                    self.samples.append((time.perf_counter(), sum(rss), rss[0], len(rss)))
            except psutil.Error:
                return
            self.stop.wait(0.01)

    def finish(self):
        self.stop.set()
        self.thread.join()
        return dict(peak_tree_mib=max(s[1] for s in self.samples)/2**20,
                    peak_root_mib=max(s[2] for s in self.samples)/2**20,
                    cpu_s=sum(self.cpu.values()), samples=len(self.samples),
                    peak_processes=max(s[3] for s in self.samples))


def build(src, dest, header):
    build_dir = dest / "build"
    prefix = dest / "install"
    if build_dir.exists():
        raise FileExistsError(f"Expected a new directory for a clean build: {build_dir}")
    if header:
        (build_dir / "include/nlohmann").mkdir(parents=True)
        shutil.copy2(header, build_dir / "include/nlohmann/json.hpp")
    sp.run(["cmake", "-S", src, "-B", build_dir, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
            "-DBUILD_TESTING=OFF", "-DRUTIS_EXAMPLES=OFF", f"-DCMAKE_INSTALL_PREFIX={prefix}"], check=True)
    def timed_build():
        start = time.perf_counter()
        with sp.Popen(["cmake", "--build", build_dir, "-j", "3"]) as p:
            monitor = Monitor(p)
            code = p.wait()
            elapsed = time.perf_counter() - start
            stats = monitor.finish()
            if code:
                raise RuntimeError(f"build failed, exit {code}")
        return dict(stats, wall_s=elapsed)

    stats = timed_build()
    # Only the object just created in this new build tree is invalidated.
    obj, = (build_dir/"CMakeFiles/rutis.dir/src").glob("core.cpp.o*")
    if obj.suffix not in (".obj", ".o") or not obj.resolve().is_relative_to(build_dir.resolve()):
        raise ValueError(obj)
    obj.unlink()
    stats["recompile"] = timed_build()
    sp.run(["cmake", "--install", build_dir, "--strip"], check=True)
    stats.update(host_bytes=next((prefix / "bin").glob("rutis-host*")).stat().st_size)
    (dest/"build.json").write_text(json.dumps(stats, indent=2))
    print(dest.name, stats, flush=True)



def compile_driver(folder):
    prefix = folder/"install"
    exe = folder/("driver.exe" if os.name == "nt" else "driver")
    flags = ["-static", "-lws2_32", "-lbcrypt"] if os.name == "nt" else ["-pthread"]
    sp.run(["c++", "-std=c++20", "-O3", "-DNDEBUG", "-I", prefix/"include",
            Path(__file__).with_name("driver.cpp"), prefix/"lib/librutis.a", *flags, "-o", exe], check=True)
    return exe


def core(exe):
    with sp.Popen([exe], stdout=sp.PIPE, text=True) as process:
        monitor = Monitor(process)
        out, _ = process.communicate(timeout=60)
        resources = monitor.finish()
        if process.returncode:
            raise RuntimeError(process.returncode)
        return dict(ms=json.loads(out), resources=resources)


MARKER = """from rutis import define_plugin
TAG = {tag}
def apply(ctx, config):
    class Service:
        def get(self): return [TAG, config['n']]
    ctx.provide('marker', Service())
    {action}
plugin = define_plugin(apply, provides={{'marker': {{'get':'sync'}}}},
    config={{'type':'object','properties':{{'n':{{'type':'integer'}}}}}})
"""
READER = """from rutis import define_plugin
def apply(ctx, config):
    service = ctx.use('marker')
    class Reader:
        async def read(self): return service.get()
    ctx.provide('reader', Reader())
plugin = define_plugin(apply, inject=['marker'], provides={'reader':{'read':'async'}})
"""


def host(exe, repo, soak=False):
    env = dict(os.environ, PYTHONDONTWRITEBYTECODE="1", RUTIS_PYTHON_PATH=str(repo/"python/rutis"))
    with tempfile.TemporaryDirectory(prefix="rutis bench ") as temp:
        here = Path(temp)
        config = here/"rutis.json"
        src = here/"marker.py"
        src.write_text(MARKER.format(tag=1, action="pass"))
        (here/"reader.py").write_text(READER)
        (here/"other.py").write_text("from rutis import define_plugin\nplugin=define_plugin(lambda ctx, config: None)\n")

        def save(n):
            config.write_text(json.dumps({"runtimes": {"py": {"python": sys.executable}}, "rows": [
                {"id": "reader", "name": "py:reader"}, {"id": "other", "name": "py:other"},
                {"id": "marker", "name": "py:marker", "config": {"n": n}}]}))

        save(1)
        with sp.Popen([exe, config], stdin=sp.PIPE, stdout=sp.PIPE, text=True, env=env) as process:
            monitor = Monitor(process)
            result = {"ms": {}, "tree_mib": {}, "root_mib": {}, "peak_mib": {}}

            def request(op):
                start = time.perf_counter()
                process.stdin.write(op + "\n")
                process.stdin.flush()
                reply = json.loads(process.stdout.readline())
                if op == "reject":
                    if "candidate failed" not in reply["error"]:
                        raise RuntimeError(reply)
                elif reply["error"] and op != "read":
                    raise RuntimeError(reply)
                if op != "read":
                    rss = monitor.root.memory_info().rss
                    total = rss + sum(c.memory_info().rss for c in monitor.root.children(recursive=True))
                    peak = max([total] + [s[1] for s in monitor.samples if s[0] >= start])
                    result["tree_mib"][op] = total/2**20
                    result["root_mib"][op] = rss/2**20
                    result["peak_mib"][op] = peak/2**20
                    result["ms"][op] = reply["ms"] / (100 if op == "calls" else 1)
                return reply

            try:
                initial = request("cold")
                assert request("calls")["value"] == [1, 1]
                save(2)
                request("config")
                assert request("read")["value"] == [1, 2]
                src.write_text(MARKER.format(tag=2, action="pass"))
                request("check")
                result["check_isolated"] = request("read")["value"] == [1, 2]
                src.write_text(MARKER.format(tag=333, action="pass"))
                changed = request("refresh")
                assert request("read")["value"] == [333, 2]
                assert initial["status"]["rows"]["other"] == changed["status"]["rows"]["other"]
                if soak:
                    result["series"] = []
                    for i in range(1, 21):
                        tag = 5000 + i
                        src.write_text(MARKER.format(tag=tag, action="pass"))
                        version = request("refresh")
                        assert request("read")["value"] == [tag, 2 if i == 1 else 5*(i-1)+2]
                        jobs = []
                        for n in range(5*i-2, 5*i+3):
                            save(n)
                            jobs.append(request("config")["ms"])
                            assert request("read")["value"] == [tag, n]
                        result["series"].append(dict(iteration=i, tree_mib=result["tree_mib"]["config"],
                            root_mib=result["root_mib"]["config"], refresh_ms=version["ms"],
                            config_ms=jobs, children=len(monitor.root.children(recursive=True))))
                    return result
                src.write_text(MARKER.format(tag=4444, action="raise RuntimeError('candidate failed')"))
                failure = request("reject")
                result["retained"] = (request("read")["value"] == [333, 2]
                                      and changed["status"] == failure["status"])
            finally:
                process.stdin.close()
                process.wait(timeout=15)
                result["resources"] = monitor.finish()
            return result


def stats(values):
    return {"median": statistics.median(values),
            "p95": sorted(values)[math.ceil(0.95*len(values))-1]}


def compare(work, repo):
    paths = {name: compile_driver(work/name) for name in ["before", "after"]}
    raw = {name: dict(build=json.loads((work/name/"build.json").read_text()),
                      core=core(exe), host=[]) for name, exe in paths.items()}
    for i in range(10):
        for name in (list(paths) if i % 2 == 0 else list(paths)[::-1]):
            sample = host(paths[name], repo)
            if i:
                raw[name]["host"].append(sample)
            print(i, name, sample["ms"], sample["check_isolated"], sample["retained"], flush=True)
    (work/"samples.json").write_text(json.dumps(raw, indent=2))
    summary = {}
    for name, item in raw.items():
        runs = item["host"]
        record = dict(build=item["build"], core_resources=item["core"]["resources"],
                      core_ms={k: stats(v) for k, v in item["core"]["ms"].items()},
                      isolated=sum(s["check_isolated"] for s in runs), retained=sum(s["retained"] for s in runs))
        for metric in ["ms", "root_mib", "tree_mib", "peak_mib", "resources"]:
            record[metric] = {k: stats([s[metric][k] for s in runs]) for k in runs[0][metric]}
        summary[name] = record
    (work/"summary.json").write_text(json.dumps(summary, indent=2))
    assert summary["after"]["retained"] == summary["after"]["isolated"] == 9

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("before", type=Path)
    parser.add_argument("after", type=Path)
    parser.add_argument("work", type=Path)
    parser.add_argument("--header", type=Path)
    parser.add_argument("--step", choices=["build", "run", "both", "soak"], default="both")
    args = parser.parse_args()
    trees = {"before": args.before, "after": args.after}
    if args.step == "soak":
        exe = "driver.exe" if os.name == "nt" else "driver"
        results = {name: host(args.work.resolve()/name/exe, args.after.resolve().parent, True)
                   for name in trees}
        (args.work/"soak.json").write_text(json.dumps(results, indent=2))
        for name, data in results.items():
            samples = data["series"]
            print(name, "first", samples[0], "last", samples[-1],
                  "children", sorted(set(s["children"] for s in samples)))
        return
    if args.step != "run":
        for name, tree in trees.items():
            build(tree.resolve(), args.work.resolve()/name, args.header)
    if args.step != "build":
        compare(args.work.resolve(), args.after.resolve().parent)


if __name__ == "__main__":
    main()
