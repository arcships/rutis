"""Build a Rutis application with automatic or explicitly selected FTLC scheduling."""
import argparse
import os
from pathlib import Path
import subprocess

from compiler import build_ftlc, compiler, CPP, HERE, OUT


def command(cc, out, entry, plugins, *, workers=4, quantum=250, unwind=False,
            opt="-O3", fibers=True, thread_limit=64, audit=False,
            async_mode=False, spares=4, compute=(), automatic=False, previous=False, adaptive=True, affine=(), dns_cache_ms=0, foreign_mode="learn"):
    if foreign_mode not in ("learn","guarded","queued"):
        raise ValueError("unknown FTLC foreign call policy")
    if not 0 <= dns_cache_ms <= 60000:
        raise ValueError("expected DNS cache lifetime in 0..60000 ms")
    if automatic:
        if compute: raise ValueError('automatic scheduling discovers compute leaves')
        async_mode=True
    entry = Path(entry).resolve()
    files = [Path(p).resolve() for p in plugins]
    leaves = [Path(p).resolve() for p in compute]
    if not 0 <= spares <= 64 or (async_mode and not fibers):
        raise ValueError("expected 0..64 spare workers and a fiber scheduler")
    if leaves and (not async_mode or set(files).intersection(leaves)):
        raise ValueError("compute sources require --async and must not be polling sources")
    if not all(f.is_file() and ";" not in str(f) for f in [entry,*files,*leaves]):
        raise ValueError("expected existing source files without semicolons in their paths")
    if not 1 <= workers <= 64 or quantum <= 0:
        raise ValueError("expected 1..64 workers and a positive time slice")
    env = dict(os.environ)
    for name in ("AUTO", "ENGINE_SRC", "ADAPTIVE", "AFFINE", "BASE", "SOURCES", "COMPUTE", "UNWIND", "AUDIT", "DEBUG"):
        env.pop("RUTIS_FTLC_"+name, None)
    args = build_ftlc.command(str(cc), CPP, out, entry, opt)
    sources = [p.as_posix() for p in files+leaves if p.suffix in (".cpp",".cc",".cxx") and p != entry]
    if fibers:
        env["RUTIS_FTLC_SOURCES"] = ";"+";".join(f.as_posix() for f in files)+";"
        if automatic:
            env["RUTIS_FTLC_AUTO"]="1"
            env["RUTIS_FTLC_BASE"]=CPP.as_posix()
            internal=["fibers.cpp","scheduler.inc","io.inc"]
            env["RUTIS_FTLC_SOURCES"]=";"+";".join((HERE/p).as_posix() for p in internal)+";"
            args.insert(2,"-DRUTIS_FTLC_AUTO")
            if not previous:
                args.insert(2,"-DRUTIS_FTLC_EXTENDED")
                if adaptive:
                    args.insert(2,"-DRUTIS_FTLC_ADAPTIVE")
                    if foreign_mode!="queued":
                        args.insert(2,"-DRUTIS_FTLC_LEARN")
                        env["RUTIS_FTLC_SOURCES"]+=(HERE/"learn.inc").as_posix()+";"
                        if foreign_mode=="guarded":
                            args.insert(2,"-DRUTIS_FTLC_GUARDED")
                    args.insert(2,f"-DRUTIS_DNS_CACHE_MS={dns_cache_ms}")
                    env["RUTIS_FTLC_ADAPTIVE"]="1"
                    env["RUTIS_FTLC_AFFINE"]=";"+";".join(p.lower() for p in affine)+";"
                env["RUTIS_FTLC_SOURCES"]+=(HERE/"extended.inc").as_posix()+";"
        if unwind:
            env["RUTIS_FTLC_UNWIND"] = "1"
        if audit:
            env["RUTIS_FTLC_AUDIT"] = "1"
        args[2:2] = ["-DRUTIS_FTLC_FIBERS", f"-DRUTIS_FIBER_WORKERS={workers}",
                     f"-DRUTIS_QUANTUM_US={quantum}"]
        if async_mode:
            args[2:2] = ["-DRUTIS_FTLC_ASYNC", f"-DRUTIS_SPARES={spares}"]
            if leaves:
                env["RUTIS_FTLC_COMPUTE"] = ";"+";".join(f.as_posix() for f in leaves)+";"
        sources.insert(0, (HERE/"fibers.cpp").as_posix())
    elif thread_limit != 64:
        args.insert(2, f"-DRUTIS_THREAD_LIMIT={thread_limit}")
    args[-3:-3] = sources
    return args,env


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--entry", type=Path, default=HERE/"test.cpp")
    parser.add_argument("--plugin", type=Path, action="append", help="instrument this plugin unit or header")
    parser.add_argument("--out", type=Path, default=OUT/"rutis-preempt.exe")
    parser.add_argument("--unwind", action="store_true", help="allow throwing cancellation at eligible polls")
    parser.add_argument("--auto", action="store_true", help="infer scheduling and adapt supported I/O, lock and foreign calls")
    parser.add_argument("--dns-cache-ms",type=int,default=0,
                        help="positive name cache lifetime in milliseconds, default off")
    parser.add_argument("--foreign-mode",choices=("learn","guarded","queued"),
                        help="import policy for --auto (learn by default, guarded keeps first-stall protection)")
    parser.add_argument("--thread-bound",action="append",default=[],metavar="DLL",
                        help="keep a thread-affine third-party DLL on the calling lane")
    parser.add_argument("--source", type=Path, action="append", default=[], help="additional translation unit for --auto")
    parser.add_argument("--async", dest="async_mode", action="store_true", help="enable the Windows x64 interrupt and stealing scheduler")
    parser.add_argument("--compute", type=Path, action="append", default=[], help="audit and authorize a separate poll-free compute unit")
    parser.add_argument("--spares", type=int, default=4, help="maximum compensation workers")
    parser.add_argument("--workers", type=int, default=4)
    parser.add_argument("--quantum", type=int, default=250, help="target microseconds per ready task")
    parser.add_argument("--debug", action="store_true", help="build the application at -O0")
    parser.add_argument("--test", action="store_true", help="run the supplied infinite-loop regression")
    args = parser.parse_args()
    regression = args.entry.resolve()==HERE/"test.cpp"
    if args.test and not regression:
        parser.error("--test uses the bundled entry")
    if args.auto and (args.compute or args.plugin):
        parser.error("--auto takes ordinary --source units, without --compute or --plugin")
    if args.dns_cache_ms and (not args.auto or not 0<=args.dns_cache_ms<=60000):
        parser.error("--dns-cache-ms needs --auto and 0..60000 ms")
    if args.foreign_mode and not args.auto:
        parser.error("--foreign-mode requires --auto")
    if args.thread_bound and not args.auto:
        parser.error("--thread-bound requires --auto")
    if args.source and not args.auto:
        parser.error("--source requires --auto")
    if not args.auto and not regression and not args.plugin:
        parser.error("specify the source path(s) to instrument with --plugin")
    out = args.out.resolve()
    out.parent.mkdir(exist_ok=True, parents=True)
    cmd,env = command(compiler(async_mode=args.async_mode,automatic=args.auto),out,args.entry,
                      args.source if args.auto else ([args.entry] if regression else args.plugin),
                      automatic=args.auto, affine=args.thread_bound, dns_cache_ms=args.dns_cache_ms,
                      foreign_mode=args.foreign_mode or "learn",
                      async_mode=args.async_mode, spares=args.spares, compute=args.compute,
                      workers=args.workers, quantum=args.quantum, unwind=regression or args.unwind,
                      opt="-O0" if args.debug else "-O3", audit=True)
    if args.auto and args.entry.resolve()==(CPP/"src/main.cpp").resolve():
        stage=build_ftlc.enable_modules(cmd,out.parent,build_ftlc.compiler(os.environ.get("FTLC")))
        env["RUTIS_FTLC_ENGINE_SRC"]=stage.as_posix()+"/"
    subprocess.run(cmd,env=env,check=True,timeout=240)
    print(out,flush=True)
    if args.test:
        subprocess.run([out], check=True, timeout=15)


if __name__ == "__main__":
    main()
