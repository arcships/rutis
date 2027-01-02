"""Exercise go install module@version against an isolated file proxy and real Rutis SDK."""
import argparse
from pathlib import Path
from zipfile import ZipFile
import json
import shutil
import tempfile

from language_packages import Project, change


def release(proxy,path,version,module):
    folder=proxy/module/"@v"
    folder.mkdir(parents=True,exist_ok=True)
    (folder/(version+".info")).write_text(json.dumps({
        "Version":version,"Time":"2025-10-01T00:00:00Z"}),encoding="utf8")
    with (folder/"list").open("a",encoding="utf8") as out: out.write(version+"\n")
    shutil.copy2(path/"go.mod",folder/(version+".mod"))
    with ZipFile(folder/(version+".zip"),"w") as z:
        for p in path.rglob("*"):
            rel=p.relative_to(path)
            if rel.parts[0] in ("host","rutistest") or "fixtures" in rel.parts: continue
            if p.name.endswith("_test.go") or not p.is_file(): continue
            if p.name in ("go.mod","go.sum") or p.suffix==".go":
                z.write(p,module+"@"+version+"/"+rel.as_posix())


def test(work,opts):
    cli=Project(work,opts)
    proxy=work/"proxy"
    # The proxy is a temporary, immutable set of test files with no external
    # fallback. Never disable the checksum database in an actual user build.
    cli.env.update(GOPROXY=proxy.resolve().as_uri(),GOSUMDB="off",GOPRIVATE="",GONOPROXY="none",
                   GOMODCACHE=str(work/"module-cache"),GOENV="off",GOTOOLCHAIN="local",CGO_ENABLED="0")
    sdk=opts.tool.resolve().parents[1]/"share/rutis/sdk/go/rutis"
    if not sdk.is_dir(): sdk=Path(__file__).resolve().parents[2]/"go/rutis"
    release(proxy,sdk,"v0.26.0","github.com/arcships/rutis/go/rutis")
    module="example.org/agents/rutiscount"
    cli(work,"new","remote","--kind","go")
    source=work/"remote/remote"
    change(source/"go.mod","rutis.local/remote",module)
    release(proxy,source,"v1.0.0",module)
    change(source/"main.go","return 1, nil","return 42, nil")
    release(proxy,source,"v1.1.0",module)
    cli(work,"new","reader")
    app=work/"reader"
    cli(app,"add",module+"@v1.0.0")
    assert cli(app,"invoke","remote.read")=="1"
    cli(app,"upgrade","go:"+module+"@v1.1.0")
    assert cli(app,"invoke","remote.read")=="42"
    print("PASS isolated go install, module pin, upgrade and restart",flush=True)
    cli(work,"new","native","--kind","go")
    local=work/"native/native"
    original={k.name:k.read_bytes() for k in local.iterdir() if k.is_file()}
    cli(app,"add","../native/native")
    assert cli(app,"invoke","native.read")=="1" and cli(app,"invoke","remote.read")=="42"
    assert original=={k.name:k.read_bytes() for k in local.iterdir() if k.is_file()}
    cli.consumer()
    (app/".rutis").rename(work/"old")
    proxy.rename(work/"offline")
    local.rename(work/"unavailable")
    cli(app,"install","--frozen")
    assert cli(app,"invoke","native.read")=="1" and cli(app,"invoke","remote.read")=="42"
    cli(app,"remove","native")
    assert cli(app,"invoke","remote.read")=="42"
    cli(app,"remove","rutiscount")
    assert cli(app,"list")=="0 package(s)"
    print("PASS relative module, unchanged author files, offline rehydration and independent removal",flush=True)


if __name__=="__main__":
    parser=argparse.ArgumentParser()
    parser.add_argument("host")
    parser.add_argument("--tool",type=Path,default=Path(__file__).resolve().parents[1]/"tools/rutis.py")
    with tempfile.TemporaryDirectory(prefix="rutis modules ") as tmp:
        test(Path(tmp),parser.parse_args())
