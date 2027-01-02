"""Check the proved arithmetic against the header used by the C++ host and explore reloads."""
import argparse
import json
import shutil
import os
if __package__:
    from . import refinement, observations
    from .protocols import outcome, require, input_digest, JAR_SHA, ROOT
else:
    import refinement, observations
    from protocols import outcome, require, input_digest, JAR_SHA, ROOT
from hashlib import sha256
from pathlib import Path
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
GENERATORS={"Handles.lean":"module_handles.hpp","Contracts.lean":"contracts.hpp"}


MODELS={
    "ModuleReload": {},
    "GraphMigration": {},
    "NativeTransaction": {"busy":"Drained","cancel":"Drained","publishRejected":"Atomic",
                          "discard":"NoLostWrite","early":"CleanAfterCommit"},
    "CallCompletion": {"retry":"Once","late":"Once","keep":"Closed","leak":"Grant"},
}

def native_digest():
    files=[p for p in HERE.iterdir() if p.suffix in (".lean",".tla",".cfg",".py",".cpp")]
    files.append(HERE.parent/"src/transition.hpp")
    files.extend(HERE.parent/"src"/name for name in observations.SITES)
    files.extend((ROOT/"specs").glob("*/*.tla"))
    return input_digest(files)


def check(lean, jar, report=None, projection=None, mutations=False):
    with tempfile.TemporaryDirectory() as tmp:
        work=Path(tmp)
        if not projection:
            projection=work/("projection.exe" if os.name=="nt" else "projection")
            source=HERE/"projection.cpp"
            cmd=(["cl","/nologo","/EHsc","/std:c++20",source,"/Fe:"+str(projection)]
                 if os.name=="nt" and shutil.which("cl")
                 else [os.getenv("CXX","c++"),"-std=c++20",source,"-o",projection])
            subprocess.run(cmd,cwd=work,check=True,timeout=120)
        if report:
            report.parent.mkdir(parents=True,exist_ok=True)
        run_checks(lean,jar,report,projection,report.parent if report else work,mutations)


def run_checks(lean, jar, report, projection, evidence, mutations):
    require(sha256(jar.read_bytes()).hexdigest()==JAR_SHA,"expected TLC v1.7.4")
    before=native_digest()
    if report:
        report.unlink(missing_ok=True)
    for source,header in GENERATORS.items():
        generated = subprocess.check_output([lean, "--run", source], cwd=HERE, text=True, encoding="utf8")
        if generated != (HERE.parent/"src"/header).read_text(encoding="utf8"):
            raise SystemExit(f"{header} differs from {source}")
        print(f"PASS Lean {source} -> {header}", flush=True)
    results={}
    for model,mutations in MODELS.items():
        for change,inv in {"none":None,**mutations}.items():
            with tempfile.TemporaryDirectory() as tmp:
                shutil.copyfile(HERE/(model+".tla"),Path(tmp)/(model+".tla"))
                cfg=(HERE/(model+".cfg")).read_text(encoding="utf8")
                (Path(tmp)/(model+".cfg")).write_text(cfg.replace('Mutation = "none"',f'Mutation = "{change}"'),
                                                       encoding="utf8")
                dump=[] if inv else ["-dump","dot,actionlabels",model+".dot"]
                run=subprocess.run(["java","-XX:+UseParallelGC","-Xmx1g","-cp",jar.resolve(strict=True),
                                    "tlc2.TLC","-workers","1","-metadir","states",*dump,model],cwd=tmp,
                                   stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=180)
                log=run.stdout.decode("utf8","replace")
                got=outcome(log,run.returncode)
                expected="ok" if inv is None else "violated:"+inv
                if got!=expected or inv is None:
                    print(log,flush=True)
                key=model+"/"+change
                require(got==expected,f"{key} expected {expected}, got {got}")
                if not inv:
                    shutil.copyfile(Path(tmp)/(model+".dot"),evidence/(model+".dot"))
                results[key]=got
                print("PASS",key,got,flush=True)
    proof=refinement.compare(lean,projection,evidence)
    if mutations:
        refinement.negative_checks(lean,evidence)
    if report:
        require(before==native_digest(),"native checks changed during verification")
        report.write_text(json.dumps(dict(inputs=before,jar=JAR_SHA,cases=results,refinement=proof),indent=2)+"\n",encoding="utf8")


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("jar", type=Path)
    parser.add_argument("--lean", default="lean")
    parser.add_argument("--report",type=Path)
    parser.add_argument("--projection",type=Path,help="use a prebuilt rutis-projection binary")
    parser.add_argument("--negative",action="store_true",help="also require Lean to reject six changed inputs")
    args=parser.parse_args()
    lean = str(Path(args.lean).resolve()) if Path(args.lean).is_file() else args.lean
    check(lean, args.jar, args.report, args.projection, args.negative)
