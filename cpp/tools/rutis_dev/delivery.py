"""Use the shipped C++ host for all checks, test calls, development and deployment."""
import hashlib
import copy
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
from zipfile import ZipFile, ZIP_DEFLATED

from . import rust, languages
from .packages import Error, encode, plain, sources
from .project import CONFIG, LOCK

HOME = Path(__file__).resolve().parents[2]
SDK = HOME/"include/rutis/module.hpp"
EXE = "rutis-host.exe" if os.name=="nt" else "rutis-host"


def executable():
    override = os.environ.get("RUTIS_HOST")
    candidates = ([Path(override)] if override else
                  [HOME/"bin"/EXE, HOME.parent/"target/ftlc/release"/EXE, HOME.parent/"target/ftlc/bin"/EXE])
    for path in candidates:
        if path.is_file():
            return path.resolve()
    raise Error("build rutis-host first or set RUTIS_HOST")


def python_sdk():
    for path in [HOME/"python", HOME.parent/"python/rutis"]:
        if (path/"rutis/__main__.py").is_file():
            return path
    return None


def script_source(lang):
    key="RUTIS_"+lang.upper()+"_RUNTIME"
    path="node/rutis-runtime" if lang=="node" else "bun/rutis-bun"
    for source in ([Path(os.environ[key])] if key in os.environ else [])+[HOME/"share/rutis/sdk"/path,HOME.parent/path]:
        if (source/"package.json").is_file() and (source/"src").is_dir():
            return source.resolve()
    return None


def node_cache(source):
    cache=Path(os.environ.get("RUTIS_CACHE",Path.home()/".cache/rutis"))
    h=hashlib.sha256()
    for p in sorted([source/"package-lock.json",source/"package.json",*(source/"src").rglob("*")]):
        if p.is_file(): h.update(p.relative_to(source).as_posix().encode()+b"\0"+p.read_bytes())
    return cache.resolve()/"node"/rust.target()/h.hexdigest()


def copy_script(source,destination,lang):
    if not source: raise Error(f"missing {lang} runtime, set RUTIS_{lang.upper()}_RUNTIME")
    destination.mkdir(parents=True,exist_ok=True)
    for key in ("package.json","LICENSE","LICENSE.md"):
        if plain(source/key).is_file(): shutil.copy2(source/key,destination/key)
    from .packages import tree
    for p in tree(source/"src"):
        if p.suffix not in {".mjs",".js",".ts",".json",".cjs"}: continue
        to=destination/p.relative_to(source)
        to.parent.mkdir(parents=True,exist_ok=True)
        shutil.copy2(p,to)
    if lang=="node":
        npm=shutil.which("npm.cmd" if os.name=="nt" else "npm")
        if not npm: raise Error("packaging the Node runtime requires npm on the build machine")
        shutil.copy2(plain(source/"package-lock.json"),destination)
        if subprocess.run([npm,"ci","--omit=dev","--ignore-scripts","--no-bin-links","--prefer-offline",
                           "--no-audit","--no-fund"],cwd=destination,timeout=240).returncode:
            raise Error("npm ci failed for the Node runtime")


def setup():
    source=script_source("node")
    if not source: raise Error("missing Node runtime source, set RUTIS_NODE_RUNTIME")
    target=node_cache(source)
    if not target.exists():
        target.parent.mkdir(parents=True,exist_ok=True)
        with tempfile.TemporaryDirectory(dir=target.parent) as temp:
            copy_script(source,Path(temp)/"node","node")
            try: (Path(temp)/"node").rename(target)
            except FileExistsError: pass
    if not (target/"node_modules/tsx").is_dir(): raise Error(f"invalid Node runtime cache: {target}")
    print(f"ready node {target}")


def environment(root,host=None):
    env=dict(os.environ, PYTHONDONTWRITEBYTECODE="1")
    if host is None:
        host=executable()
        py=python_sdk()
        # A managed Python or C++ app should not scan or hash the JS SDK.
        active=None
        if (root/CONFIG).is_file() and not (root/"rutis.dev.json").exists():
            from .packages import decode
            doc=decode((root/CONFIG).read_bytes())
            from .project import all_rows
            if not isinstance(doc.get("runtimes",{}),dict): raise Error("invalid runtimes")
            active=set(doc.get("runtimes",{}))
            for row in all_rows(doc.get("rows",[])):
                if isinstance(row,dict) and not row.get("group"):
                    name=row.get("name","")
                    active.add(name.partition(":")[0] if isinstance(name,str) and ":" in name else "node")
        for lang in languages.SCRIPT:
            if active is not None and lang not in active: continue
            source=script_source(lang)
            if source and lang=="node" and not (source/"node_modules/tsx").is_dir():
                source=node_cache(source)
                if not (source/"node_modules/tsx").is_dir(): source=None
            if source:
                env["RUTIS_"+lang.upper()+"_RUNTIME"]=str(source)
    else:
        py=host.parent.parent/"python"
        for key in ("PYTHONPATH","RUTIS_PYTHON_PATH","FTLC","FTLC_SOURCE","RUTIS_HOST","RUTIS_OPENSSL_DIR","RUTIS_NODE_RUNTIME","RUTIS_BUN_RUNTIME","NODE_PATH"):
            env.pop(key,None)
    if py and py.is_dir():
        env["RUTIS_PYTHON_PATH"]=str(py)
    if any(host.parent.glob("libssl-*-x64.dll")):
        env["RUTIS_OPENSSL_DIR"]=str(host.parent)
    return host,env


def run(root,*args,host=None,check_exit=True,**kwargs):
    host,env=environment(root,host)
    result=subprocess.run([host,*args],cwd=root,env=env,**kwargs)
    if check_exit and result.returncode:
        raise SystemExit(result.returncode)
    return result


def tests(root,host=None):
    files=sorted((root/"tests").glob("*.json"))
    if not files:
        raise Error("no cases, add tests/*.json")
    for path in files:
        run_cases(path,host.parent.parent/"app" if host else root,host)


def run_cases(path,root,host):
    cases=[]
    if path.is_file():
        items=json.loads(path.read_bytes())
        if not isinstance(items,list):
            raise Error(f"{path.name}: expected an array of cases")
        for i,item in enumerate(items,1):
            if (not isinstance(item,dict) or not isinstance(item.get("call"),str)
                    or not isinstance(item.get("args",[]),list) or ("expect" in item)==("error" in item)):
                raise Error(f"{path.name}:{i}: expected call and either expect or error")
            cases.append((f"{path.name}:{i}",item))
    if not cases:
        raise Error("no cases, add tests/*.json")
    requests=[dict(op="call",target=c["call"],args=c.get("args",[])) for _,c in cases]
    requests.append({"op":"shutdown"})
    result=run(root,"run","--stdio","--wait-ready",host=host,timeout=90,stdout=subprocess.PIPE,
               input=b"".join(json.dumps(c).encode()+b"\n" for c in requests))
    replies=[json.loads(line[7:]) for line in result.stdout.splitlines() if line.startswith(b"rutis> ")]
    if len(replies)!=len(cases)+2 or not replies[0]["ok"] or not replies[-1]["ok"]:
        raise Error("incomplete host test session")
    for (where,case),reply in zip(cases,replies[1:]):
        if "error" in case:
            ok=not reply["ok"] and case["error"] in reply["error"]
        else:
            ok=reply["ok"] and encode(reply["value"])==encode(case["expect"])
        if not ok:
            raise Error(f"{where} {case['call']}: expected {case}, got {reply}")
        print(f"PASS {where} {case['call']}")


def stage(project, target, host):
    root=project.root
    installed=project.verified()
    payload=sources(root,project.meta)
    doc=copy.deepcopy(project.config)
    kinds=set(project.meta["plugins"].values())|{p["kind"] for p in project.pins.values()}
    for lang in sorted(kinds.intersection(languages.SCRIPT)):
        settings=doc["runtimes"][lang]
        source=(root/settings["runtime"]).resolve() if "runtime" in settings else script_source(lang)
        copy_script(source,target/"runtimes"/lang,lang)
        settings["runtime"]="../runtimes/"+lang
    payload[CONFIG]=encode(doc)
    payload[LOCK]=encode(project.old)
    for key in ("LICENSE","LICENSE.md"):
        if plain(root/key).is_file():
            payload[key]=(root/key).read_bytes()
    for name,data in installed.items():
        payload[".rutis/"+name]=data
    for key,data in payload.items():
        path=target/"app"/key
        path.parent.mkdir(parents=True,exist_ok=True)
        path.write_bytes(data)
        if languages.is_program(key):
            path.chmod(0o755)
    binary=target/"bin"
    binary.mkdir()
    shutil.copy2(host,binary/EXE)
    worker = host.with_name(EXE.replace("-host","-ftlc"))
    if worker.is_file():
        shutil.copy2(worker,binary)
        for name in ("FTLC-LICENSE","FTLC-APACHE-2.0.txt"):
            for folder in (host.parent,host.parent.parent/"share/rutis",host.parent.parent):
                if (folder/name).is_file():
                    shutil.copy2(folder/name,target)
                    break
            else:
                raise ValueError("missing compiler notice "+name)
    for key in ("LICENSE","FTLC-LICENSE","OPENSSL-LICENSE"):
        src=HOME/key
        if src.is_file() and not (target/key).exists():
            shutil.copy2(src,target)
    if not (target/"LICENSE").exists() and (HOME.parent/"LICENSE").is_file():
        shutil.copy2(HOME.parent/"LICENSE",target)
    if os.name=="nt":
        for directory in (host.parent,Path(os.environ.get("RUTIS_OPENSSL_DIR","C:/msys64/ucrt64/bin"))):
            for v in (4,3):
                pair=[directory/f"lib{lib}-{v}-x64.dll" for lib in ("ssl","crypto")]
                if all(p.is_file() for p in pair):
                    for p in pair:
                        shutil.copy2(p,binary)
                    license=directory.parent/"share/licenses/openssl/LICENSE"
                    if license.is_file():
                        shutil.copy2(license,target/"OPENSSL-LICENSE")
                    break
            else:
                continue
            break
        compiler=Path(os.environ.get("FTLC_SOURCE",HOME.parent/"target/ftlc/toolchain/upstream"))
        if (compiler/"LICENSE").is_file() and not (target/"FTLC-LICENSE").exists():
            shutil.copy2(compiler/"LICENSE",target/"FTLC-LICENSE")
    if "py" in project.meta["plugins"].values() or any(p["kind"]=="py" for p in project.pins.values()):
        py=python_sdk()
        if not py:
            raise Error("missing Rutis Python SDK")
        shutil.copytree(py/"rutis",target/"python/rutis",ignore=shutil.ignore_patterns("__pycache__","*.pyc"))
    if os.name=="nt":
        shutil.copy2(HOME/"tools/native.ps1",binary)
        (target/"run.ps1").write_text('''$ErrorActionPreference="Stop"
$env:RUTIS_PYTHON_PATH=Join-Path $PSScriptRoot "python"
$env:RUTIS_OPENSSL_DIR=Join-Path $PSScriptRoot "bin"
if (!$args.Count) { $args=@("run") }
Push-Location (Join-Path $PSScriptRoot "app")
try { & "$PSScriptRoot/bin/native.ps1" "$PSScriptRoot/bin/rutis-host.exe" @args }
finally { Pop-Location }
exit $LASTEXITCODE
''',encoding="utf8")
    else:
        p=target/"run"
        p.write_text('''#!/bin/sh
set -eu
cd "$(dirname "$0")/app"
export RUTIS_PYTHON_PATH="$PWD/../python"
if [ "$#" = 0 ]; then set -- run; fi
exec ../bin/rutis-host "$@"
''',encoding="utf8")
        p.chmod(0o755)


def bundle(project,out):
    host=executable()
    name=project.meta["name"]+"-"+project.meta["version"]+".zip"
    out.mkdir(parents=True,exist_ok=True)
    with tempfile.TemporaryDirectory(dir=out) as tmp:
        target=Path(tmp).resolve()/"staged"
        stage(project,target,host)
        archive=target.parent/name
        with ZipFile(archive,"w",compression=ZIP_DEFLATED) as z:
            for f in sorted(target.rglob("*")):
                if f.is_file():
                    z.write(f,f.relative_to(target))
        extracted=target.parent/"unpacked"
        with ZipFile(archive) as z:
            z.extractall(extracted)
            if os.name!="nt":
                for info in z.infolist():
                    if (info.external_attr>>16)&0o111: (extracted/info.filename).chmod(0o755)
        staged=extracted/"bin"/EXE
        if os.name!="nt":
            staged.chmod(0o755)
            for program in (extracted/"app").rglob("bin/*"):
                if program.is_file() and languages.is_program(program.as_posix()):
                    program.chmod(0o755)
        run(extracted/"app","check","--strict",host=staged,timeout=90,stdout=subprocess.DEVNULL)
        if any((project.root/"tests").glob("*.json")):
            tests(project.root,host=staged)
        else:
            # A schema check does not run the load hook. Refuse a bundle
            # whose fresh deployment cannot start even without an app suite.
            started=run(extracted/"app","run","--stdio","--wait-ready",host=staged,timeout=60,
                        input=b'{"op":"shutdown"}\n',stdout=subprocess.PIPE)
            replies=[json.loads(line[7:]) for line in started.stdout.splitlines() if line.startswith(b"rutis> ")]
            if len(replies)!=2 or not all(reply["ok"] for reply in replies) or any(
                    row["state"]!="running" for row in replies[0]["value"]["rows"].values()):
                raise Error("deployed application failed to start")
        with archive.open("rb") as stream:
            digest=hashlib.file_digest(stream,"sha256").hexdigest()
        archive.replace(out/name)
        (out/(name+".sha256")).write_text(digest+"  "+name+"\n",encoding="ascii")
    print(f"bundled {out/name}")
