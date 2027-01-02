"""Compile Dim's Unix server test with one extra case in a disposable, locked checkout."""
import json
from pathlib import Path
import shutil
import subprocess as sp
import sys

DIM = "f6ea5e1414ecf4941f20fdfa0c94aaed5b912035"


def revision(root):
    return sp.check_output(["git", "rev-parse", "HEAD"], cwd=root, text=True).strip()


if __name__ == "__main__":
    root = Path(sys.argv[1]).resolve(strict=True)
    output = Path(sys.argv[2]).resolve()
    if revision(root) != DIM or sp.check_output(["git","status","--porcelain"],cwd=root):
        raise SystemExit("requires clean Dim checkout at "+DIM)
    source = root/"crates/dim-app-server/tests/transport_flow/foreign_rows.rs"
    original = source.read_bytes()
    try:
        source.write_bytes(original+b"\n"+Path(__file__).with_name("switch.rs").read_bytes())
        with sp.Popen(["cargo","test","--locked","-p","dim-app-server","--test","transport_flow",
                       "--no-run","--message-format=json-render-diagnostics"],cwd=root,
                      stdout=sp.PIPE,text=True) as p:
            files = [r["executable"] for r in map(json.loads,p.stdout)
                     if r.get("executable") and r["target"]["name"]=="transport_flow"]
            if p.wait() or len(files)!=1:
                raise SystemExit("Dim transport_flow build failed")
            output.parent.mkdir(parents=True,exist_ok=True)
            shutil.copy2(files[0],output)
    finally:
        source.write_bytes(original)
    sp.run(["git","diff","--exit-code"],cwd=root,check=True)
