"""Local registries with real npm and wheel clients. Optional real semver and humanize."""
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from io import BytesIO
from pathlib import Path
from zipfile import ZipFile
import argparse
import base64
import hashlib
import json
import os
import shutil
import subprocess as sp
import sys
import tarfile
import tempfile
import threading
import time

from host import ROOT, ENV, HOST, request, receive

JS='''
import {definePlugin} from "./sdk/index.mjs"
DEPS
export default definePlugin({
  provides:{versions:{major:"sync"}},
  apply(ctx) {
    if (REJECT) throw new Error("incompatible npm plugin")
    ctx.provide("versions",{major(){return VALUE}})
  }
})
'''
PY='''
from rutis import define_plugin
DEPS
def apply(ctx,cfg):
    service=ctx.use("versions")
    class Read:
        async def today(self):
            n=service.major()*1001
            return VALUE
    ctx.provide("report",Read())
plugin=define_plugin(apply,inject=["versions"],provides={"report":{"today":"async"}})
'''
SECOND='''
from rutis import define_plugin
def apply(ctx,cfg):
    class Health:
        def count(self): return 42
    ctx.provide("health",Health())
plugin=define_plugin(apply,provides={"health":{"count":"sync"}})
'''


def npm(version,real=False):
    n={"1.0.0":"1","1.1.0":"2","1.2.0":"3"}[version]
    code=JS.replace("REJECT","true" if version=="1.1.0" else "false")
    code=code.replace("DEPS","import semver from 'semver'" if real else "")
    code=code.replace("VALUE",f'semver.major("{n}.2.3")' if real else n)
    meta=dict(name="rutis-version-probe",version=version,type="module",main="index.mjs",
              dependencies={"semver":"7.7.3"} if real else {})
    files={"package.json":json.dumps(meta).encode(),"index.mjs":code.encode()}
    for k in ("index","advanced","values"):
        files["sdk/"+k+".mjs"]=(ROOT/("node/rutis/src/"+k+".mjs")).read_bytes()
    blob=BytesIO()
    with tarfile.open(fileobj=blob,mode="w:gz") as tar:
        for name,data in files.items():
            item=tarfile.TarInfo("package/"+name)
            item.size=len(data)
            tar.addfile(item,BytesIO(data))
    return meta,blob.getvalue()


def wheel(real):
    plugin=PY.replace("DEPS","import humanize" if real else "").replace(
        "VALUE","humanize.intcomma(n)" if real else 'f"{n:,}"')
    blob=BytesIO()
    with ZipFile(blob,"w") as z:
        prefix="rutis_paper-1.0.0.dist-info/"
        dep="Requires-Dist: humanize==4.14.0\n" if real else ""
        z.writestr(prefix+"WHEEL","Wheel-Version: 1.0\nRoot-Is-Purelib: true\nTag: py3-none-any\n")
        z.writestr(prefix+"METADATA","Metadata-Version: 2.1\nName: rutis-paper\nVersion: 1.0.0\n"+dep)
        z.writestr(prefix+"entry_points.txt","[rutis.plugins]\nsummary = page:plugin\nhealth = healthy:plugin\n")
        z.writestr("page.py",plugin)
        z.writestr("healthy.py",SECOND)
        z.writestr(prefix+"RECORD","".join(name+",,\n" for name in z.namelist())+prefix+"RECORD,,\n")
    return "rutis_paper-1.0.0-py3-none-any.whl",blob.getvalue()


@contextmanager
def registry(assets):
    files={}
    class Serve(BaseHTTPRequestHandler):
        def do_GET(self):
            key=self.path.split("?",1)[0]
            if key not in files:
                self.send_error(404)
                return
            payload,content=files[key]
            self.send_response(200)
            self.send_header("Content-Type",content)
            self.send_header("Content-Length",str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)
        def log_message(self,*_): pass
    with ThreadingHTTPServer(("127.0.0.1",0),Serve) as server:
        url="http://127.0.0.1:"+str(server.server_port)
        python={"rutis-paper":wheel(bool(assets))}
        js={"rutis-version-probe":[npm(v,bool(assets)) for v in ("1.0.0","1.1.0","1.2.0")]}
        if assets:
            semver=assets/"semver-7.7.3.tgz"
            with tarfile.open(semver) as f:
                js["semver"]=[(json.load(f.extractfile("package/package.json")),semver.read_bytes())]
            humanize=next(assets.glob("humanize-4.14.0-*.whl"))
            python["humanize"]=(humanize.name,humanize.read_bytes())
        for dist,(filename,data) in python.items():
            files["/simple/"+dist+"/"]=(f'<html><body><a href="/{filename}">{filename}</a></body></html>'.encode(),"text/html")
            files["/"+filename]=(data,"application/octet-stream")
        for name,items in js.items():
            versions={}
            for meta,blob in items:
                version=meta["version"]
                path=f"/{name}/-/{name}-{version}.tgz"
                integrity="sha512-"+base64.b64encode(hashlib.sha512(blob).digest()).decode()
                versions[version]={**meta,"dist":{"tarball":url+path,"integrity":integrity}}
                files[path]=(blob,"application/octet-stream")
            doc={"name":name,"dist-tags":{"latest":version},"versions":versions}
            files["/"+name]=(json.dumps(doc).encode(),"application/json")
        t=threading.Thread(target=server.serve_forever,daemon=True)
        t.start()
        try: yield url
        finally:
            server.shutdown()
            t.join()


class Tool:
    def __init__(self,tool,base):
        self.tool=tool
        self.registry=base/"registry"
        self.env=dict(ENV,RUTIS_HOST=str(HOST),RUTIS_REGISTRY=str(self.registry),
                      RUTIS_CACHE=str(base/"cache"),PYTHONUTF8="1",
                      RUTIS_NODE_RUNTIME=str(ROOT/"node/rutis-runtime"),
                      RUTIS_BUN_RUNTIME=str(ROOT/"bun/rutis-bun"))
        self.env.update(PIP_CONFIG_FILE=os.devnull,NO_PROXY="127.0.0.1,localhost",
                        no_proxy="127.0.0.1,localhost",npm_config_fetch_retries="0",
                        npm_config_cache=str(base/"npm-cache"),PIP_RETRIES="0")
        for key in ("PIP_EXTRA_INDEX_URL","PIP_NO_INDEX","PIP_FIND_LINKS","npm_config_offline"):
            self.env.pop(key,None)

    def __call__(self,root,*args,fail=None):
        p=sp.run([sys.executable,"-B",self.tool,"-C",root,*args],env=self.env,
                 capture_output=True,text=True,encoding="utf8",errors="replace",timeout=300)
        assert p.returncode==(1 if fail else 0),(args,p.stdout,p.stderr)
        if fail: assert fail in p.stderr and "Traceback" not in p.stderr,p.stderr
        return p.stdout.strip()


def migrate(root,cli):
    legacy=root/"archive"
    target=root/"converted"
    legacy.mkdir()
    plugins=legacy/"plugins"
    plugins.mkdir()
    (plugins/"data").write_bytes(b"existing user data")
    (legacy/"package-lock.json").write_text(json.dumps({"lockfileVersion":3,"packages":{
        "node_modules/rutis-version-probe":{"version":"1.0.0"}}}))
    cfg=dict(format=1,id="legacy",runtimes={"node":{},"py":{"project":"plugins"}},
        installed={"rutis-version-probe":{"from":"npm:rutis-version-probe"},
                   "py:health":{"from":"pypi:rutis-paper"},"py:summary":{"from":"pypi:rutis-paper"}},
        rows=[{"id":"old","name":"rutis-version-probe"},{"id":"ready","name":"py:health"},
              {"id":"nested","group":True,"config":[{"id":"page","name":"py:summary"}]}])
    (legacy/"rutis.json").write_text(json.dumps(cfg))
    def files(): return {f.relative_to(legacy):f.read_bytes() for f in legacy.rglob("*") if f.is_file()}
    initial=files()
    cli(legacy,"migrate","subtree",fail="separate destination")
    cli(legacy,"migrate",target,fail="missing exact version for pypi")
    assert not target.exists() and initial==files()
    (plugins/"uv.lock").write_text('[[package]]\nname = "rutis-paper"\nversion = "1.0.0"\n')
    initial=files()
    cli(legacy,"migrate",target,"--pin","npm:rutis-version-probe@1.2.0",fail="conflicts with locked")
    assert not target.exists() and files()==initial
    doc=json.loads(initial[Path("package-lock.json")])
    doc["packages"]["node_modules/rutis-version-probe"]["integrity"]="sha512-bad"
    (legacy/"package-lock.json").write_text(json.dumps(doc))
    cli(legacy,"migrate",target,fail="integrity differs")
    assert not target.exists()
    (legacy/"package-lock.json").write_bytes(initial[Path("package-lock.json")])
    for broken,error in [([None],"expected a row object"),([{"group":True,"config":False}],"expected an array")]:
        (legacy/"rutis.json").write_text(json.dumps(dict(cfg,rows=broken)))
        cli(legacy,"migrate",target,fail=error)
        assert not target.exists()
    (legacy/"rutis.json").write_bytes(initial[Path("rutis.json")])
    out=cli(legacy,"migrate",target)
    assert "migrated 3 installed entries" in out and initial==files()
    cli(legacy,"migrate",target,fail="destination already exists")
    assert initial==files()
    cli(target,"verify")
    doc=json.loads((target/"rutis.json").read_bytes())
    assert doc["id"]=="legacy" and doc["rows"][2]==cfg["rows"][2] and "installed" not in doc
    assert doc["rows"][0]["id"]=="old" and doc["rows"][0]["name"].startswith("node:./.rutis/")
    assert all((target/path).read_bytes()==data for path,data in initial.items() if path.name!="rutis.json")
    report=json.loads((target/"rutis.migration.json").read_bytes())
    assert report["sourceFiles"]["rutis.json"]==hashlib.sha256(initial[Path("rutis.json")]).hexdigest()
    assert report["lockSha256"]==hashlib.sha256((target/"rutis.lock").read_bytes()).hexdigest()
    assert cli(target,"invoke","report.today")=='"1,001"'
    assert cli(target,"invoke","health.count")=="42"
    cli(target,"install","--frozen")
    cli(target,"remove","rutis_paper",fail="remove configured row")
    assert initial==files()
    print("PASS side-by-side migration, exact ecosystem locks, nested rows and data",flush=True)


def check(root,tool,assets):
    cli=Tool(tool,root)
    cli(root,"new","shop")
    shop=root/"shop"
    def version(): return cli(shop,"invoke","report.today")
    def saved(): return [(shop/k).read_bytes() for k in ("rutis.json","rutis.lock","rutis.package.json","package-lock.json","uv.lock")]
    for lock in ("package-lock.json","uv.lock"): (shop/lock).write_text("private to the legacy project")
    with registry(assets) as url:
        cli.env.update(PIP_INDEX_URL=url+"/simple",npm_config_registry=url+"/")
        migrate(root,cli)
        cli(shop,"add","npm:rutis-version-probe@1.0.0","pypi:rutis-paper@1.0.0")
        assert version()=='"1,001"'
        assert cli(shop,"invoke","health.count")=="42"
        before=saved()
        cli.env["PIP_NO_INDEX"]="1"
        cli(shop,"upgrade","rutis_version_probe")
        assert saved()==before
        print("PASS npm and PyPI resolution, two entry points and Python -> Node call",flush=True)
        cli(shop,"upgrade","npm:rutis-version-probe@1.1.0",fail="Previous version retained")
        assert saved()==before and version()=='"1,001"'
        cli(shop,"upgrade","npm:rutis-version-probe@1.2.0")
        assert version()=='"3,003"'
        assert saved()[-2:]==before[-2:]
        print("PASS bad npm update rejected, restart kept v1, v1.2 active, ecosystem locks untouched",flush=True)
    # Drop both the original source server and the installed bytes.
    # A frozen install may only consult the immutable snapshot registry.
    cli.env.update(npm_config_offline="true",PIP_NO_INDEX="1")
    (shop/".rutis").rename(root/"before")
    cli(shop,"install","--frozen")
    assert version()=='"3,003"'
    lock=json.loads((shop/"rutis.lock").read_bytes())
    key=lock["packages"]["rutis_paper"]["sha256"]
    archive=cli.registry/"origins"/(key+".zip")
    payload=archive.read_bytes()
    with ZipFile(archive,"w") as z: z.writestr("changed",b"corrupt")
    cli(shop,"install","--frozen",fail="digest mismatch")
    archive.write_bytes(payload)
    assert version()=='"3,003"'
    print("PASS offline frozen install and tamper rejection",flush=True)
    file=shop/"rutis.json"
    doc=json.loads(file.read_bytes())
    one=next(r for r in doc["rows"] if r["name"]=="py:summary")
    doc["rows"].append({"id":"nested","group":True,"config":[dict(one,id="twin")]})
    file.write_text(json.dumps(doc))
    before=saved()
    cli(shop,"remove","rutis_paper",fail="remove configured row twin")
    assert saved()==before
    doc["rows"].pop()
    file.write_text(json.dumps(doc))
    keep=shop/".rutis/private.txt"
    keep.write_text("do not remove")
    cli(shop,"remove","rutis_paper",fail="unrecognized file in .rutis")
    assert keep.read_text()=="do not remove"
    keep.rename(shop/"private.txt")
    cli(shop,"remove","rutis_paper")
    assert cli(shop,"invoke","versions.major")=="3"
    assert (shop/"private.txt").is_file() and saved()[-2:]==before[-2:]
    print("PASS other consumers, nested rows and user files preserved",flush=True)


if __name__=="__main__":
    if not __debug__: raise SystemExit("run with assertions enabled")
    parser=argparse.ArgumentParser()
    parser.add_argument("host")
    parser.add_argument("--assets",type=Path)
    parser.add_argument("--tool",type=Path,default=ROOT/"cpp/tools/rutis.py")
    args=parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="rutis ecosystem ") as root:
        check(Path(root),args.tool.resolve(),args.assets)
