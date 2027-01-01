"""Build the published Go fixture at pinned commits, outside this checkout."""
import io
import json
from pathlib import Path
import subprocess
import tempfile
from zipfile import ZipFile
from host import HOST,ROOT,ENV
import os

RELEASES={
    "0.12.0":("0d2c186492a2527246fa5f1f595b8726c6adbee9",2),
    "0.22.0":("601c771a0dcac363c69307b869bea4023ffc55fc",4),
}

def run(version,commit,protocol):
    with tempfile.TemporaryDirectory(prefix="rutis old sdk ") as tmp:
        w=Path(tmp)
        raw=subprocess.check_output(["git","archive","--format=zip",commit,"go/rutis"],cwd=ROOT)
        with ZipFile(io.BytesIO(raw)) as z:
            z.extractall(w)
        binary=w/("legacy.exe" if os.name=="nt" else "legacy")
        subprocess.run(["go","build","-o",binary,"./internal/fixtures/weather"],
                       cwd=w/"go/rutis",env=dict(ENV,GOWORK="off"),check=True,timeout=120)
        data={"id":"main","runtimes":{"go":{"binaries":[str(binary)]}},"rows":[{"id":"old","name":"go:weather"}]}
        (w/"rutis.json").write_text(json.dumps(data))
        p=subprocess.run([HOST,"check","rutis.json"],cwd=w,env=ENV,capture_output=True,text=True,timeout=15)
        print(version,p.returncode,p.stderr.strip()[:600],flush=True)
        assert p.returncode==1 and "protocol" in p.stderr and "5" in p.stderr and str(protocol) in p.stderr and "upgrade" in p.stderr

if __name__=="__main__":
    for name,(commit,protocol) in RELEASES.items():
        run(name,commit,protocol)
