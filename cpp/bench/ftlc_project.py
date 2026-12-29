"""Windows x64, real Rutis files, from save to verified live service response."""
import argparse
import json
import os
from pathlib import Path
import platform
import re
import subprocess
import tempfile
import time

from ftlc_iteration import build_ftlc, counters, measure, summarize
from project import EXE, LABEL, SUFFIX, Project, save, prepare

clock = time.perf_counter_ns


def dispatch_edit(i):
    # Install a cross-unit dependency, then alternate caller and callee.
    # Every edit inverts the observed error for a seven-argument request.
    if i%2:
        start = "if (dot == std::string::npos"
        a = "if (args.size()==7 || dot == std::string::npos"
        b = a.replace("==7","==42")
        return "src/main.cpp", (start if i==1 else b if i%4==1 else a, a if i%4==1 else b)
    a = "if (is_array()) return data_.array->size();"
    b = "if (is_array()) return data_.array->size()==7 ? 42 : data_.array->size();"
    return "src/value.cpp", (a,b) if i%4==2 else (b,a)


class Buffers:
    def __init__(self, root, host, workload, durable):
        import sys
        sys.path.insert(0, str(Path(__file__).resolve().parents[1]/"project"))
        from editor import Editor
        self.editor = Editor(host.proc.stdin,host.proc.stdout,durable=durable,on_log=host.log.append)
        self.expected = {}
        self.readers = {}
        self.root = root
        paths = {"status":["loader"], "nested":["core"], "dispatch":["main","value"],
                 "mixed":["loader","core","main","value"]}[workload]
        for name in paths:
            path = "cpp/src/"+name+".cpp"
            text = self.editor.open(path)
            self.expected[path] = text
            self.readers[path] = (root/path).open("rb",buffering=0)
            if self.readers[path].read().decode("utf-8-sig").replace("\r\n","\n")!=text:
                raise AssertionError("initial source mismatch "+path)

    def apply(self, host, path, changes):
        from project import fields
        receipt = self.editor.edit("cpp/"+path,*changes)
        host.log.append(receipt)
        info = fields(receipt)
        if not info["buffered"] or info["open_us"] or info["read_us"] or info["durable"]!=self.editor.durable:
            raise AssertionError(receipt)
        host.write_ms = info["sync_us"]/1000
        return info

    def check(self, name, changes):
        # Independent byte comparison through another handle. Not used to
        # supply the edit or the response expected from the running service.
        path = "cpp/"+name
        text = self.expected[path]
        for old,new in changes:
            if text.count(old)!=1:
                raise AssertionError(old)
            text = text.replace(old,new)
        self.expected[path] = text
        reader = self.readers[path]
        reader.seek(0)
        if reader.read().decode("utf-8-sig").replace("\r\n","\n")!=text:
            raise AssertionError("disk mismatch "+path)

    def finish(self):
        for path,reader in self.readers.items():
            reader.close()
            self.editor.close(path)
            if (self.root/path).read_text(encoding="utf-8-sig")!=self.expected[path]:
                raise AssertionError("final disk mismatch "+path)


def iteration(root, host, cc, i, workload="status",buffers=None):
    mixed = workload=="mixed"
    if mixed:
        # One live process. The caller and callee use the edited error
        # message from core.cpp as well as the alternating argument test.
        cycle,slot = divmod(i-1,6)
        workload = ("status","nested","dispatch","dispatch","request","items")[slot]
        i = 2*cycle+slot-1 if workload=="dispatch" else cycle+1
    exe = root/"cold.exe"
    path = "src/loader.cpp"
    def code(n):
        if not n:
            return LABEL
        return f'? (name.size() < {n+30} ? "local{n}" : "other") : id'
    changes = (code(i-1),code(i))
    check = "local"+str(i)
    if workload=="dispatch":
        path,changes = dispatch_edit(i)
        absent = f"service absent is offline {cycle+1}" if mixed else "service absent is not available"
        check = "expected service.method" if i%2 else absent
    if workload=="nested":
        # Real in-class method with preprocessing, throws and a local RAII type.
        path = "src/core.cpp"
        def suffix(n):
            return f'" is offline {n}"' if n else SUFFIX
        changes = (suffix(i-1),suffix(i))
        check = f"service absent is offline {i}"
    if workload=="request":
        path = "src/main.cpp"
        def error(n):
            return f"unknown op {n} " if n else "unknown operation "
        changes = (error(i-1),error(i))
        check = error(i)+"bad"
    if workload=="items":
        path = "src/value.cpp"
        def guarded(n):
            msg = f"expected object {n}" if n else "expected object"
            return 'if (is_null()) return empty;\n    if (!is_object()) throw std::invalid_argument("'+msg+'");'
        changes = (guarded(i-1),guarded(i))
        check = f"expected object {i}"
    if host:
        edits = [changes]
        if mixed and workload=="dispatch" and i==1:
            # Exercise the const overload and its local static via the live
            # call interface. Both edits apply to the same invoke() body.
            dot = "auto dot = target.rfind('.');"
            edits.append((dot,'if (target=="test.items") (void)args.items();\n    '+dot))
        pos = len(host.log)
        start = counters(host.proc._handle)
        t0 = clock()
        counts = buffers.apply(host,path,edits) if buffers else host.changed(path,*edits)
        t1 = clock()
        if workload in ("dispatch","nested"):
            args = [] if mixed and workload=="nested" else list(range(7))
            result = host.request("call",ok=False,target="absent.get",args=args)
        elif workload=="request":
            result = host.request("bad",ok=False)
        elif workload=="items":
            result = host.request("call",ok=False,target="test.items",args=[])
        else:
            result = host.request("status")["services"]["rutis/loader"]
        if result!=check:
            raise AssertionError((result,check))
        t2 = clock()
        if buffers:
            buffers.check(path,edits)
        t3 = clock()
        now = counters(host.proc._handle)
        now["cpu_ms"] -= start["cpu_ms"]
        now.pop("faults")
        row = dict(now,file_ms=host.write_ms,compiler_ms=counts["us"]/1000,generated=counts["generated"],
                   switched=counts["switched"],callers=counts["callers"],jit_bytes=counts["jit_bytes"])
        if buffers:
            row.update(disk_checked_ms=(t3-t0)/1e6,revision=counts["revision"],written=counts["written"],
                       worker_without_write_ms=(counts["us"]-counts["sync_us"])/1000)
        row.update(ir=counts["ir"],parsed=counts.get("parsed",-1),lowered=counts.get("lowered",-1),
                   body=int(" mode=body " in host.log[-1]),compact=int(" reason=compact " in host.log[-1]))
        row.update({key:counts.get(key,-1) for key in ("ast_bytes","shared_bytes","regions","reclaimed",
                    "images","retired","literal_bytes","freed_literals","pins","pinned_bytes","release_errors","refresh_us","read_us","open_us")})
        for line in host.log[pos:]:
            match = re.match(r"^\s*(lex \+ preprocess|parse \+ sema|lower to IR|optimize \+ codegen|write object|link \+ publish)\s+([\d.]+) us",line)
            if match:
                name = match[1].split()[0]+"_ms"
                row[name] = float(match[2])/1000
    else:
        cmd = build_ftlc.command(cc,root/"cpp",exe)
        t0 = clock()
        save(root,path,changes)
        compiler = measure(cmd)
        t1 = clock()
        with subprocess.Popen([exe,"dev",".","--stdio"],cwd=root,text=True,encoding="utf-8",
                              stdin=subprocess.PIPE,stdout=subprocess.PIPE) as proc:
            try:
                def read():
                    line = proc.stdout.readline()
                    if not line.startswith("rutis> "):
                        raise AssertionError(line)
                    return json.loads(line[7:])["value"]
                read()
                proc.stdin.write('{"op":"status"}\n')
                proc.stdin.flush()
                reply = read()
                if reply["services"]["rutis/loader"]!=check:
                    raise AssertionError((reply,check))
                t2 = clock()
                now = counters(proc._handle)
            finally:
                proc.stdin.close()
                proc.wait(timeout=10)
        if proc.returncode:
            raise RuntimeError(f"host failed {proc.returncode}")
        row = dict(cpu_ms=compiler["cpu_ms"]+now["cpu_ms"],compiler_ms=compiler["wall_ms"],
                   peak_ws_mib=max(compiler["working_set_mib"],now["peak_ws_mib"]),
                   peak_commit_mib=max(compiler["commit_mib"],now["peak_commit_mib"]))
    return dict(row,total_ms=(t2-t0)/1e6,save_to_ready_ms=(t1-t0)/1e6,verify_ms=(t2-t1)/1e6)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--exe",type=Path,default=EXE)
    cli.add_argument("--compiler",default=os.environ.get("FTLC"))
    cli.add_argument("--runs",type=int,default=21)
    cli.add_argument("--out",type=Path,default=EXE.parent/"iterations.json")
    cli.add_argument("--project-only",action="store_true")
    cli.add_argument("--work-dir",type=Path,help="parent for a disposable source copy, e.g. on the project volume")
    cli.add_argument("--phases",action="store_true")
    cli.add_argument("--buffered",action="store_true",help="edit resident sources and verify disk contents on every round")
    cli.add_argument("--durable",action="store_true",help="also flush the file to storage before every switch")
    cli.add_argument("--interval-ms",type=int,default=0)
    cli.add_argument("--workload",choices=["status","dispatch","nested","mixed"],default="status")
    cli.add_argument("--no-warmup",action="store_true",help="count every edit including the first")
    cli.add_argument("--require-reclaim",action="store_true",help="check live image counts and bounded JIT pages")
    cli.add_argument("--force-full",action="store_true",help="disable fragment compilation in the project host")
    cli.add_argument("--require-body",action="store_true",help="fail if any edit misses the single-body path")
    args = cli.parse_args()
    if args.durable and not args.buffered:
        cli.error("--durable requires --buffered")
    if args.buffered and not args.project_only:
        cli.error("--buffered requires --project-only")
    if args.require_reclaim:
        args.require_body=True
        if not args.project_only:
            cli.error("--require-reclaim requires --project-only")
    if args.force_full and args.require_body:
        cli.error("choose one of --force-full and --require-body")
    if args.workload!="status" and not args.project_only:
        cli.error("dispatch, nested and mixed require --project-only")
    cc = build_ftlc.compiler(args.compiler)
    if args.runs<1:
        cli.error("runs must be positive")
    results = dict(platform=platform.platform(),runs=args.runs,
                   compiler=subprocess.check_output([cc,"--version"],text=True).strip())
    warmup = 0 if args.no_warmup else 1
    results["warmup_edits"] = warmup
    results["force_full"] = args.force_full
    results["workload"] = args.workload
    results["buffered"] = args.buffered
    results["durable"] = args.durable
    results["interval_ms"] = args.interval_ms
    if args.work_dir:
        args.work_dir=args.work_dir.resolve()
        args.work_dir.mkdir(parents=True,exist_ok=True)
    results["work_directory"]=str(args.work_dir or tempfile.gettempdir())
    for mode in (["project"] if args.project_only else ["fresh","project"]):
        with tempfile.TemporaryDirectory(prefix="rutis project bench ",dir=args.work_dir) as tmp:
            root = Path(tmp)
            prepare(root)
            setup = {}
            if mode=="fresh":
                samples = [iteration(root,None,cc,i) for i in range(1,args.runs+warmup+1)]
            else:
                started = clock()
                env = dict(os.environ)
                if args.force_full:
                    env["RUTIS_FTLC_FULL"] = "1"
                else:
                    env.pop("RUTIS_FTLC_FULL",None)
                if args.phases:
                    env["RUTIS_FTLC_TIMING"] = "1"
                with Project(root,args.exe.resolve(),env=env,timeout=max(120,args.runs*(4+args.interval_ms/1000))) as host:
                    setup["startup_ms"] = (clock()-started)/1e6
                    if args.buffered:
                        attached = clock()
                        buffers = Buffers(root,host,args.workload,args.durable)
                        setup["attach_ms"] = (clock()-attached)/1e6
                    else:
                        buffers = None
                    setup["initial"] = counters(host.proc._handle)
                    setup["index"] = host.ready
                    samples = []
                    for i in range(1,args.runs+warmup+1):
                        if args.interval_ms:
                            time.sleep(args.interval_ms/1000)
                        sample = iteration(root,host,cc,i,args.workload,buffers)
                        if args.force_full and " reason=forced " not in host.log[-1]:
                            raise AssertionError((i,host.log[-1]))
                        if args.require_body and any(sample[k]!=1 for k in
                                ("body","parsed","lowered","ir","generated","switched")):
                            raise AssertionError((i,host.log[-1]))
                        if args.require_body and sample["regions"]>=0:
                            live = min(i,{"mixed":6,"dispatch":2}.get(args.workload,1))
                            if sample["regions"]!=live or sample["reclaimed"]!=i-live:
                                raise AssertionError(("revision retention",i,host.log[-1]))
                        if args.require_reclaim:
                            n={"mixed":6,"dispatch":2}.get(args.workload,1)
                            if (sample["images"]!=min(i,n) or sample["retired"]!=max(0,i-n) or
                                    sample["regions"]!=sample["images"] or sample["pins"]<0 or sample["release_errors"]!=0):
                                raise AssertionError(("image retention",i,host.log[-1]))
                            if i>n and (sample["pinned_bytes"]!=samples[n-1]["pinned_bytes"] or
                                        sample["jit_bytes"]>samples[n-1]["jit_bytes"]+n*4096):
                                raise AssertionError(("growing JIT storage",i,host.log[-1]))
                        samples.append(sample)
                        if args.runs>=1000 and i%1000==0:
                            window=samples[-1000:]
                            print("edit",i,"max_ms",round(max(x["total_ms"] for x in window),3),
                                  "at_least_10",sum(x["total_ms"]>=10 for x in window),
                                  "ws_mib",round(sample["ws_mib"],3),"private_mib",round(sample["private_mib"],3),
                                  "jit_bytes",sample["jit_bytes"],"retired",sample["retired"],flush=True)
                    setup["steady"] = counters(host.proc._handle)
                    if buffers:
                        closing = clock()
                        buffers.finish()
                        setup["flush_close_and_reread_ms"] = (clock()-closing)/1e6
                        setup["checked_files"] = len(buffers.expected)
                    setup["pid"] = host.proc.pid
            measured = samples[warmup:]
            # Only the full driver emits lex and object timings. Keep distinct
            # optional phases in the raw samples for mixed-mode runs.
            keys = set.intersection(*(set(s) for s in measured))
            summary = summarize([{k:v for k,v in s.items() if k in keys} for s in measured])
            if mode=="project":
                names = {"mixed":("status","call","invoke","size","request","items"),
                         "dispatch":("invoke","size"),"nested":("call",)}.get(args.workload,("status",))
                for step,s in enumerate(samples):
                    s["function"] = names[step%len(names)]
            setup["mean_cpu_ms"] = sum(s["cpu_ms"] for s in measured)/len(measured)
            setup["under_10ms"] = sum(s["total_ms"]<10 for s in measured)
            setup["slow_10ms"] = [i+1+warmup for i,s in enumerate(measured) if s["total_ms"]>=10]
            setup["under_50ms"] = sum(s["total_ms"]<50 for s in measured)
            setup["slow_50ms"] = [i+1+warmup for i,s in enumerate(measured) if s["total_ms"]>=50]
            setup["under_100ms"] = sum(s["total_ms"]<100 for s in measured)
            setup["slow_edits"] = [i+1+warmup for i,s in enumerate(measured) if s["total_ms"]>=100]
            if mode=="project":
                setup["body_edits"] = sum(s["body"] for s in measured)
                setup["compactions"] = sum(s["compact"] for s in measured)
            results[mode] = dict(setup=setup,first=samples[0] if warmup else None,samples=measured,summary=summary)
            print(mode,setup,summary,flush=True)
    args.out.parent.mkdir(exist_ok=True,parents=True)
    args.out.write_text(json.dumps(results,indent=2)+"\n",encoding="utf-8")


if __name__=="__main__":
    main()
