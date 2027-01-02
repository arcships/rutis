"""Check the proved arithmetic against the header used by the C++ host and explore reloads."""
import argparse
import json
import shutil
if __package__:
    from .protocols import outcome, require, JAR_SHA
else:
    from protocols import outcome, require, JAR_SHA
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
    h=sha256()
    for path in sorted(p for p in HERE.iterdir() if p.suffix in (".lean",".tla",".cfg",".py")):
        h.update(path.name.encode()+b"\0"+path.read_bytes().replace(b"\r\n",b"\n")+b"\0")
    return h.hexdigest()


def check(lean, jar, report=None):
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
                run=subprocess.run(["java","-XX:+UseParallelGC","-Xmx1g","-cp",jar.resolve(strict=True),
                                    "tlc2.TLC","-workers","1","-metadir","states",model],cwd=tmp,
                                   stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=180)
                log=run.stdout.decode("utf8","replace")
                got=outcome(log,run.returncode)
                expected="ok" if inv is None else "violated:"+inv
                if got!=expected or inv is None:
                    print(log,flush=True)
                key=model+"/"+change
                require(got==expected,f"{key} expected {expected}, got {got}")
                results[key]=got
                print("PASS",key,got,flush=True)
    if report:
        require(before==native_digest(),"native checks changed during verification")
        report.write_text(json.dumps(dict(inputs=before,jar=JAR_SHA,cases=results),indent=2)+"\n",encoding="utf8")


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("jar", type=Path)
    parser.add_argument("--lean", default="lean")
    parser.add_argument("--report",type=Path)
    args=parser.parse_args()
    lean = str(Path(args.lean).resolve()) if Path(args.lean).is_file() else args.lean
    check(lean, args.jar, args.report)
