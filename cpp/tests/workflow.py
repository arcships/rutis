"""Acceptance through the public commands, without a repository project or mocked host."""
import hashlib
import json
import os
from pathlib import Path
from queue import Queue
import shutil
import subprocess
import sys
import tempfile
import threading
from zipfile import ZipFile, ZIP_DEFLATED

TOOL = Path(sys.argv[2]).resolve() if len(sys.argv)>2 else Path(__file__).resolve().parents[1]/"tools/rutis.py"
ENV = dict(os.environ,PYTHONDONTWRITEBYTECODE="1",PYTHONUTF8="1")
for key in ("PYTHONPATH","RUTIS_PYTHON_PATH","RUTIS_HOST","FTLC","FTLC_SOURCE","RUTIS_REGISTRY"):
    ENV.pop(key,None)
if sys.argv[1]!="-":
    ENV["RUTIS_HOST"]=str(Path(sys.argv[1]).resolve())
else:
    ENV.pop("RUTIS_OPENSSL_DIR",None)


def command(root,*args):
    return [sys.executable,"-B",str(TOOL),"-C",str(root),*args]


def cli(root,*args,fail=None):
    p=subprocess.run(command(root,*args),env=ENV,text=True,capture_output=True,timeout=120)
    assert (p.returncode==0)==(fail is None), (args,p.returncode,p.stdout,p.stderr)
    if fail is not None:
        assert fail in p.stderr and "Traceback" not in p.stderr,(args,p.stderr)
    return p.stdout.strip()


def change(path,old,new):
    text=path.read_text()
    assert old in text,text
    path.write_text(text.replace(old,new))


def edit_live(root,scale):
    proc=subprocess.Popen(command(root,"dev","--stdio"),env=ENV,text=True,stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE,stderr=subprocess.STDOUT,errors="replace")
    q=Queue()
    def collect():
        for line in proc.stdout:
            q.put(line.strip())
        q.put(None)
    threading.Thread(target=collect,daemon=True).start()

    def read(prefix="rutis> "):
        while True:
            line=q.get(timeout=35)
            assert line is not None,"host exited"
            if line.startswith(prefix):
                return line
            print(line,flush=True)
            assert not line.startswith("rutis-host:"),line

    def request(op,**kw):
        proc.stdin.write(json.dumps(dict(op=op,**kw))+"\n")
        proc.stdin.flush()
        response=json.loads(read()[7:])
        assert response["ok"],response
        return response["value"]

    def call(target):
        return request("call",target=target)

    def generations():
        return {k:r["generation"] for k,r in request("status")["rows"].items()}

    try:
        assert json.loads(read()[7:])["ok"]
        before=generations()
        assert call("welcome.read")==1 and call("audit.value")==1
        change(root/"counter/plugin.cpp","+ delta","+ delta * 2")
        read("rutis-host: reloaded")
        after=generations()
        assert after["audit"]==before["audit"] and after["counter"]!=before["counter"]
        assert call("welcome.read")==3 and call("audit.value")==2
        change(scale/"include/step.hpp","return 1","return 2")
        change(scale/"rutis.package.json","1.0.0","1.1.0")
        cli(scale,"publish")
        assert "scale@1.0.0" in cli(root,"install","--frozen")
        assert "scale@1.1.0" in cli(root,"update")
        read("rutis-host: reloaded")
        latest=generations()
        assert latest["counter"]==after["counter"] and latest["audit"]!=after["audit"]
        assert call("welcome.read")==5 and call("audit.value")==4
        change(root/"welcome.py",".next()",".next() + 100")
        read("rutis-host: reloaded")
        assert call("welcome.read")==107 and call("audit.value")==6
        assert request("inspect")["graph"]["audit"]["resources"]["listeners"]==1
        print("PASS one live host: 1 -> 3 -> 5 -> 107, audit: 1 -> 2 -> 4 -> 6",flush=True)
        request("shutdown")
        assert proc.wait(timeout=20)==0
    finally:
        if proc.poll() is None:
            proc.stdin.close()
            proc.wait(timeout=20)


def workflow(base):
    work=base/"developer workspace"
    work.mkdir()
    ENV["RUTIS_REGISTRY"]=str(work/"registry")
    root=work/"shop"
    scale=work/"scale"
    audit=work/"audit"
    assert cli(work,"new","shop")=="created shop (app)"
    cli(work,"new","shop",fail="destination already exists")
    assert cli(root,"plugin","counter")=="created cpp:counter"
    cli(root,"plugin","counter",fail="rutis: name already in use: counter")
    assert cli(root,"invoke","counter.next")=="1"
    assert "PASS counter.json" in cli(root,"test")
    cli(root,"plugin","welcome","--lang","py","--uses","counter")
    cli(root,"add","scale@^1.0.0",fail="rutis: no compatible package: scale (^1.0.0)")
    cli(work,"new","scale","--kind","headers")
    cli(scale,"publish")
    cli(scale,"publish",fail="version already published")
    cli(work,"new","audit","--kind","cpp","--listen","counter.changed")
    cli(audit,"add","scale@^1.0.0")
    change(audit/"audit/plugin.cpp","#include <rutis/module.hpp>","#include <rutis/module.hpp>\n#include <pkg/scale/step.hpp>")
    change(audit/"audit/plugin.cpp","+ 1","+ scale_step()")
    cli(audit,"publish")
    assert "scale@1.0.0 headers (transitive)" in cli(root,"add","audit@~1.0.0")
    cli(work,"new","probe","--kind","py","--uses","counter")
    cli(root,"add","../probe")
    assert cli(root,"invoke","probe.read")=="1"
    cli(root,"remove","probe")
    assert not (root/".rutis/packages/probe.py").exists()
    assert len(json.loads(cli(root,"check","--json")))==3
    installed=root/".rutis/include/pkg/scale/step.hpp"
    installed.write_text("changed")
    cli(root,"verify",fail="rutis: installed files changed, run install")
    cli(root,"bundle",fail="installed files changed")
    cli(root,"install","--frozen")
    assert "return 1" in installed.read_text()
    saved={n:(root/n).read_bytes() for n in ("rutis.lock","rutis.json","rutis.package.json")}
    cli(root,"add","scale@2.0.0",fail="no compatible package: scale")
    for n,data in saved.items():
        assert (root/n).read_bytes()==data
    change(root/"rutis.package.json","~1.0.0","^1.0.0")
    cli(root,"install","--frozen",fail="stale rutis.lock")
    (root/"rutis.package.json").write_bytes(saved["rutis.package.json"])
    print("PASS scaffold, local Python package, transitive install, frozen restore and rollback",flush=True)
    edit_live(root,scale)
    (root/"tests/calls.json").write_text(json.dumps([
        {"call":"welcome.read","expect":102},
        {"call":"counter.next","args":[3],"expect":8},
        {"call":"audit.value","expect":4},
        {"call":"counter.next","args":[1,2],"error":"wrong number of arguments"},
        {"call":"counter.value","expect":8}]))
    assert "PASS calls.json:5" in cli(root,"test")
    (root/".env").write_text("private")
    (root/"counter/id.key").write_text("private")
    change(root/"tests/calls.json","102","101")
    cli(root,"bundle",fail="calls.json:1")
    archive=root/"dist/shop-1.0.0.zip"
    assert not archive.exists()
    change(root/"tests/calls.json","101","102")
    cli(root,"bundle")
    assert hashlib.sha256(archive.read_bytes()).hexdigest()==archive.with_suffix(".zip.sha256").read_text().split()[0]
    deployed=base/"unrelated installation"
    with ZipFile(archive) as z:
        assert not any(k.endswith((".env",".key",".pyc")) or "tests/" in k for k in z.namelist())
        z.extractall(deployed)
        if os.name!="nt":
            for tool in ("bin/rutis-host","bin/rutis-ftlc"):
                if tool in z.namelist():
                    mode=z.getinfo(tool).external_attr>>16
                    assert mode & 0o111,tool
                    (deployed/tool).chmod(mode & 0o777)
    if len(sys.argv)>3:
        out=Path(sys.argv[3])
        out.mkdir(parents=True,exist_ok=True)
        shutil.copy2(archive,out/archive.name)
        shutil.copy2(archive.with_suffix(".zip.sha256"),out/(archive.name+".sha256"))
        source=out/"shop-sources.zip"
        with ZipFile(source,"w",compression=ZIP_DEFLATED) as z:
            for project in (root,scale,audit):
                for file in sorted(project.rglob("*")):
                    rel=file.relative_to(project)
                    if rel.parts[0] in (".rutis","dist") or not file.is_file():
                        continue
                    if file.name==".gitignore" or file.suffix in (".json",".py",".cpp",".hpp",".lock",".txt"):
                        z.write(file,file.relative_to(work))
            for file in sorted((work/"registry").glob("*.rutispkg")):
                z.write(file,file.relative_to(work))
        source.with_suffix(".zip.sha256").write_text(
            hashlib.sha256(source.read_bytes()).hexdigest()+"  "+source.name+"\n",encoding="ascii")
    cli(root,"remove","audit")
    assert cli(root,"list")=="0 package(s)"
    work.rename(base/"offline")
    if os.name=="nt":
        cmd=["powershell","-NoProfile","-ExecutionPolicy","Bypass","-File",deployed/"run.ps1"]
    else:
        cmd=["sh",deployed/"run"]
    env={k:v for k,v in ENV.items() if not k.startswith("RUTIS_")}
    p=subprocess.run([*cmd,"invoke","welcome.read","[]"],cwd=base,env=env,capture_output=True,text=True,timeout=65)
    assert p.returncode==0 and p.stdout.strip()=="102",(p.stdout,p.stderr)
    print("PASS clean deployment without registry or source checkout: 102",flush=True)


with tempfile.TemporaryDirectory(prefix="rutis workflow ") as d:
    workflow(Path(d))
