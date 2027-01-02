"""Run the original TLC matrix, including mutations, in isolated working directories."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import json
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SPECS = ROOT/"specs"
JAR_SHA = "936a262061c914694dfd669a543be24573c45d5aa0ff20a8b96b23d01e050e88"
# Prefix dispatch matches specs/*/run.sh. EventsHost is imported by EventsHostCheck.
MODULES = {
    "call-lifecycle": {"call":"CallLifecycle", "relay":"CallRelay"},
    "cross-runtime-sync": "CrossRuntimeSync",
    "event-close": "CloseAdmission",
    "event-mode-catalog": "EventModeCatalog",
    "events": {"host":"EventsHostCheck","table":"EventsTable","emit":"EventsEmit","link":"EventsLink"},
    "managed-timers": "ManagedTimers",
    "peer-rows": {"peer":"PeerRows","offers":"PeerOffers","hosted":"PeerHosted",
                  "pair":"PeerPair","svc":"PeerServices"},
    "remote-lease": {"lease":"RemoteLease","access":"AccessPoint"},
    "row-lifecycle": "RowLifecycle",
}

def require(ok, message):
    if not ok:
        raise ValueError(message)

def matrix(group):
    folder=SPECS/group
    cases={}
    modules=MODULES[group]
    for line in (folder/"expected.txt").read_text(encoding="utf8").splitlines():
        line=line.partition("#")[0].strip()
        if not line:
            continue
        name,want=line.split()
        require(name not in cases and re.fullmatch(r"[\w-]+",name),f"duplicate or invalid case {name}")
        require(re.fullmatch(r"ok|deadlock|violated:\w+",want),f"invalid oracle for {name}")
        module=modules if isinstance(modules,str) else modules[name.partition("-")[0]]
        require((folder/(module+".tla")).is_file(),f"missing module {module}")
        cases[name]=(module,want)
    files={p.stem for p in folder.glob("*.cfg")}
    require(cases and files==cases.keys(),f"{group} cfg/oracle mismatch {files ^ cases.keys()}")
    return cases

def input_digest(paths):
    # WindowsPath compares case-insensitively. Compare exact names so that
    # verification on Windows can consume receipts emitted by Linux (and vice versa).
    h=sha256()
    for path in sorted(paths, key=lambda p: p.name):
        h.update(path.name.encode()+b"\0"+path.read_bytes().replace(b"\r\n",b"\n")+b"\0")
    return h.hexdigest()


def digest(group):
    return input_digest(path for path in (SPECS/group).iterdir()
                        if path.suffix in (".cfg",".tla") or path.name=="expected.txt")

def outcome(log,code):
    if any(s in log for s in ("Exception in thread", "An exception occurred", "Java Runtime Error", "OutOfMemoryError")):
        return "failed"
    violations=re.findall(r"^Error: Invariant (\w+) is violated",log,re.M)
    if code==12 and len(violations)==1:
        return "violated:"+violations[0]
    if code==13 and "Error: Temporal properties were violated" in log:
        return "violated:liveness"
    if code==11 and "Error: Deadlock reached" in log:
        return "deadlock"
    if code==0 and "Model checking completed. No error has been found" in log and "Error:" not in log:
        return "ok"
    return "failed"

def run_case(jar,group,name,module,want,out,workers):
    # TLC can create traces and state directories even when the outcome is expected.
    with tempfile.TemporaryDirectory(dir=out) as tmp:
        for src in (SPECS/group).glob("*.tla"):
            shutil.copyfile(src,Path(tmp)/src.name)
        cfg=name+".cfg"
        shutil.copyfile(SPECS/group/cfg,Path(tmp)/cfg)
        cmd=["java","-XX:+UseParallelGC","-Xmx2g","-XX:ActiveProcessorCount="+str(max(2,workers)),
             "-Djava.io.tmpdir="+tmp,"-cp",str(jar),"tlc2.TLC","-workers",str(workers),"-metadir","states","-config",cfg,module+".tla"]
        p=subprocess.run(cmd,cwd=tmp,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=1500)
    log=p.stdout.decode("utf8","replace")
    got=outcome(log,p.returncode)
    states=re.findall(r"([\d,]+) distinct states found",log)
    count=int(states[-1].replace(",","")) if states else 0
    actions=re.findall(r"^State \d+: <(\w+)",log,re.M)
    ok=got==want and count>0 and (got=="ok" or bool(actions))
    (out/(name+".log")).write_bytes(p.stdout)
    print(f"{'PASS' if ok else 'FAIL'} {group}/{name} {got} expected {want} states={count} exit={p.returncode}",flush=True)
    return dict(name=name,module=module,exit=p.returncode,outcome=got,states=count,actions=actions,ok=ok)

def run_group(group,jar,out,workers):
    cases=matrix(group)
    before=digest(group)
    here=out/("tla-"+group)
    here.mkdir(parents=True,exist_ok=True)
    report=here/"result.json"
    report.unlink(missing_ok=True)
    rows=[run_case(jar,group,name,module,want,here,workers) for name,(module,want) in cases.items()]
    require(before==digest(group),f"{group} changed while checking")
    report.write_text(json.dumps(dict(group=group,inputs=before,jar=JAR_SHA,cases=rows),indent=2)+"\n",encoding="utf8")
    return all(row["ok"] for row in rows)

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("jar",type=Path)
    parser.add_argument("out",type=Path)
    parser.add_argument("--group",choices=MODULES)
    parser.add_argument("--jobs",type=int,default=1)
    parser.add_argument("--workers",type=int,default=2)
    args=parser.parse_args()
    jar=args.jar.resolve(strict=True)
    require(sha256(jar.read_bytes()).hexdigest()==JAR_SHA,"expected TLC v1.7.4")
    groups=[args.group] if args.group else list(MODULES)
    with ThreadPoolExecutor(args.jobs) as pool:
        results=list(pool.map(lambda g:run_group(g,jar,args.out.resolve(),args.workers),groups))
    return int(not all(results))

if __name__=="__main__":
    raise SystemExit(main())
