"""Measure identical C++ edits in a new executable and a live Rutis dev host."""
import argparse
import ctypes as ct
import hashlib
import json
from pathlib import Path
import platform
import subprocess
import sys
import tempfile
import time

from ftlc_build import build_ftlc, Counters, kernel, measure, memory, summarize, times, win

HERE = Path(__file__).resolve().parent
RESIDENT = HERE.parent/"resident"
sys.path.insert(0, str(HERE.parent/"tests"))
from resident import Host, DEFAULT_HOST

clock = time.perf_counter_ns


def edit(i):
    source = f"int transform(int x,int state){{return state+x*2+{i};}}"
    return source, [{"x": x, "expect": 7+x*2+i} for x in (3, -2)]


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def fresh(root, cc, runs, opt):
    exe = root/"once.exe"
    cmd = build_ftlc.command(cc, build_ftlc.HERE, exe, HERE/"ftlc_once.cpp", opt)
    cmd[1:1] = ["-I"+root.as_posix(), "-I"+RESIDENT.as_posix()]
    samples = []
    for i in range(runs+1):
        start = clock()
        src, checks = edit(i)
        (root/"edited.inc").write_bytes(src.encode())
        wrote = clock()
        row = measure(cmd)
        launched = clock()
        result = subprocess.run([exe], cwd=root, check=True, capture_output=True, timeout=30)
        require(json.loads(result.stdout) == [check["expect"] for check in checks], result)
        end = clock()
        row["compile_ms"] = row.pop("wall_ms")
        row.update(total_ms=(end-start)/1e6, write_ms=(wrote-start)/1e6, probe_ms=(end-launched)/1e6)
        samples.append(row)
    return dict(mode="new_executable", opt=opt, runs=runs, first=samples[0], samples=samples[1:],
                summary=summarize(samples[1:]), exe_bytes=exe.stat().st_size)


def api(name, restype, *params):
    f = getattr(kernel, name)
    f.restype = restype
    f.argtypes = params
    return f


class Account(ct.Structure):
    _fields_ = [("times", ct.c_longlong*4), ("faults", win.DWORD), ("total", win.DWORD),
                ("active", win.DWORD), ("terminated", win.DWORD)]


create = api("CreateJobObjectW", win.HANDLE, ct.c_void_p, ct.c_void_p)
join = api("AssignProcessToJobObject", win.BOOL, win.HANDLE, win.HANDLE)
query = api("QueryInformationJobObject", win.BOOL, win.HANDLE, ct.c_int, ct.c_void_p, win.DWORD, ct.c_void_p)
close = api("CloseHandle", win.BOOL, win.HANDLE)


def checked(ok):
    if not ok:
        raise ct.WinError(ct.get_last_error())


def counters(handle):
    info = Counters()
    info.size = ct.sizeof(info)
    checked(memory(handle, ct.byref(info), info.size))
    data = [ct.c_ulonglong() for _ in range(4)]
    checked(times(handle, *map(ct.byref, data)))
    return dict(cpu_ms=(data[2].value+data[3].value)/10000, ws_mib=info.ws/2**20,
                private_mib=info.private/2**20, peak_ws_mib=info.peak_ws/2**20,
                peak_commit_mib=info.peak_commit/2**20, faults=info.faults)


def resident(root, exe, runs, diagnostic):
    started = clock()
    source_file = root/("unavailable.cpp" if diagnostic else "transform.cpp")
    with Host(root, exe, timeout=max(120, runs/10)) as client:
        ready = clock()
        pid = client.proc.pid
        handle = win.HANDLE(int(client.proc._handle))
        job = create(None, None)
        checked(job)
        try:
            checked(join(job, handle))
            baseline = counters(handle)
            require(client.request("call", target="rutis/compute.step", args=[7])==7, "initial state")
            samples, readings = [], {}
            for i in range(runs+1):
                start = clock()
                if diagnostic:
                    suffix = f" is not available trial-{i:04d}"
                    src = 'const char* unavailable(){return "' + suffix + '";}'
                    expected = "absent.get verified"
                else:
                    src, checks = edit(i)
                    expected = f"eval(3)={checks[0]['expect']} eval(-2)={checks[1]['expect']}"
                source_file.write_bytes(src.encode())
                wrote = clock()
                client.event(f"reloaded {source_file.name} #{i+1} {expected}")
                done = clock()
                samples.append(dict(total_ms=(done-start)/1e6, write_ms=(wrote-start)/1e6,
                                    save_to_verified_ms=(done-wrote)/1e6))
                if i==0 or i%100==0 or i==runs:
                    readings[i] = counters(handle)
                if i==0:
                    cpu_start = time.process_time_ns()
            controller = (time.process_time_ns()-cpu_start)/1e6
            after = readings[runs]
            status = client.request("status")
            require(status==client.initial, status)
            require(client.request("call",target="rutis/compute.state")==7, "lost plugin state")
            if diagnostic:
                actual = client.request("call",target="absent.get",ok=False)
                require(actual=="service absent"+suffix, actual)
            else:
                actual = client.request("call",target="rutis/compute.eval",args=[5])
                require(actual==17+runs, actual)
            idle_start = counters(handle)
            time.sleep(5)
            idle_end = counters(handle)
            account = Account()
            checked(query(job, 1, ct.byref(account), ct.sizeof(account), None))
            require(account.total==1, f"{account.total-1} new child processes")
        finally:
            close(job)
    require(set(root.iterdir())=={root/"rutis.json",source_file}, "unexpected working-directory files")
    return dict(mode="diagnostic" if diagnostic else "resident", runs=runs, pid=pid, status=status, exe_bytes=exe.stat().st_size,
                startup_ms=(ready-started)/1e6, before=baseline, readings=readings,
                host_cpu_per_edit_ms=(after["cpu_ms"]-readings[0]["cpu_ms"])/runs,
                controller_cpu_per_edit_ms=controller/runs, idle_5s_cpu_ms=idle_end["cpu_ms"]-idle_start["cpu_ms"],
                after_idle=idle_end, new_processes=account.total-1, first=samples[0],
                samples=samples[1:], summary=summarize(samples[1:]))


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("mode", choices=["fresh", "resident", "diagnostic"])
    cli.add_argument("--compiler")
    cli.add_argument("--opt", choices=["0", "2"], default="0")
    cli.add_argument("--exe", type=Path, default=DEFAULT_HOST)
    cli.add_argument("--runs", type=int)
    cli.add_argument("--out", type=Path)
    args = cli.parse_args()
    runs = args.runs if args.runs is not None else (21 if args.mode=="fresh" else 1000)
    if runs < 1:
        cli.error("runs must be positive")
    label = "fresh-O"+args.opt if args.mode=="fresh" else "files-"+args.mode
    out = args.out or build_ftlc.DEFAULT/"measurements"/(label+".json")
    out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=out.parent.resolve(), prefix="iteration-") as tmp:
        root = Path(tmp)
        (root/"rutis.json").write_text('{"rows":[]}', encoding="utf-8")
        if args.mode=="fresh":
            binary = Path(build_ftlc.compiler(args.compiler))
            report = fresh(root, str(binary), runs, "-O"+args.opt)
        else:
            binary = args.exe.resolve()
            report = resident(root, binary, runs, args.mode=="diagnostic")
    report.update(os=platform.platform(), tool_sha256=hashlib.sha256(binary.read_bytes()).hexdigest())
    out.write_text(json.dumps(report, indent=2), encoding="utf-8")
    print(json.dumps({k: v for k, v in report.items() if k not in ["samples","readings"]}))


if __name__ == "__main__":
    main()
