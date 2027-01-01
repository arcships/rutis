"""Isolated imports from other ecosystems. Their original locks stay read-only."""
from pathlib import Path, PurePosixPath
from importlib import metadata
import hashlib
import json
import re
import os
import shutil
import subprocess as sp
import sys
import tarfile
import tempfile
import tomllib
from zipfile import ZipFile

from . import languages, rust
from .packages import Error, encode, decode, tree, plain, valid_name, digest, archive_bytes

MAX_BYTES=192*1024*1024
MAX_FILES=16000
NPM=r"(?:@[a-z0-9][a-z0-9._-]*/)?[a-z0-9][a-z0-9._-]*"
PYPI=r"[A-Za-z0-9](?:[A-Za-z0-9._-]*[A-Za-z0-9])?"
MODULE=r"[a-z0-9][a-z0-9.-]*\.[a-z]{2,}(?:/[\w.-]+)+"
VERSION=r"[a-zA-Z0-9][a-zA-Z0-9.+_-]*"


def alias(name):
    text=re.sub("[^a-z0-9_]+","_",name.lower()).strip("_")
    if not text or not text[0].isalpha(): text="pkg_"+text
    return valid_name(text)


def named(ref):
    """Aliasing is a local ownership decision, separate from the runtime entry."""
    for origin,pattern in (("npm",NPM),("pypi",PYPI),("go",MODULE)):
        if ref.startswith(origin+":"):
            body=ref[len(origin)+1:]
        elif origin=="go" and re.fullmatch(MODULE+"(@"+VERSION+")?",ref):
            body=ref
        else:
            continue
        match=re.fullmatch("("+pattern+")(?:@("+VERSION+"))?",body)
        if not match or set(body.split("/"))&{"..","."}:
            raise Error(f"invalid {origin} source: {ref}")
        return origin,*match.groups()
    return None


def js_manifest(path):
    if path.is_dir(): return decode(plain(path/"package.json").read_bytes())
    with tarfile.open(path,"r:gz") as tgz:
        info=tgz.getmember("package/package.json")
        if not info.isfile() or info.size>1024*1024: raise Error("invalid npm package manifest")
        return decode(tgz.extractfile(info).read())


def identify(root,ref):
    match=named(ref)
    if match:
        kind,name,ver=match
        return alias(name.rsplit("/",1)[-1] if kind=="go" else name),{"from":ref}
    if not ref.startswith(("./","../",".\\","..\\")) and not Path(ref).is_absolute():
        return None
    path=plain(root/ref)
    if not path.exists(): raise Error(f"missing plugin source: {ref}")
    if (path/"rutis.package.json").exists(): return None
    if (path/"package.json").is_file() or path.suffix==".tgz":
        name=js_manifest(path)["name"]
    elif (path/"pyproject.toml").is_file():
        name=tomllib.loads(plain(path/"pyproject.toml").read_text(encoding="utf8"))["project"]["name"]
    elif path.suffix==".whl":
        name=path.name.split("-")[0]
    elif (path/"go.mod").is_file() or path.is_file():
        name=path.stem
    else:
        raise Error("expected a plugin package, Python wheel, Go module or compiled SDK binary")
    relative=Path(os.path.relpath(path,root)).as_posix()
    return alias(name),{"from":relative if relative.startswith("../") else "./"+relative}


def run(args,directory,env=None,capture=False):
    try:
        result=sp.run(args,env=env,cwd=directory,timeout=300,stdout=sp.PIPE if capture else sys.stderr)
    except sp.TimeoutExpired as exc:
        raise Error(f"{Path(args[0]).name}: package command timed out") from exc
    if result.returncode: raise Error(f"{Path(args[0]).name}: package command failed with exit {result.returncode}")
    return result.stdout


def npm(stage,source,version):
    npm=shutil.which("npm.cmd" if os.name=="nt" else "npm")
    if not npm: raise Error("npm is required on the packager")
    (stage/"package.json").write_bytes(encode({"private":True,"name":"rutis-snapshot"}))
    if isinstance(source,Path):
        name=js_manifest(source)["name"]
        spec=str(source.resolve())
    else:
        name=source
        spec=name+("@"+version if version else "")
    if not re.fullmatch(NPM,name): raise Error("invalid npm package name")
    run([npm,"install","--ignore-scripts","--install-links","--no-bin-links","--no-audit","--no-fund",
         "--save-exact","--prefer-offline","--",spec],stage)
    package=plain(stage/"node_modules"/name)
    doc=decode(plain(package/"package.json").read_bytes())
    if doc.get("name")!=name: raise Error("npm source identity changed")
    kind="bun" if "@arcships/rutis-bun" in {**doc.get("dependencies",{}),**doc.get("devDependencies",{})} else "node"
    # Use the package's own exports and dependencies, including scoped names.
    (stage/"plugin.mjs").write_text("export {default} from "+json.dumps(name)+"\n",encoding="utf8")
    return dict(kind=kind,version=doc["version"],package=name,entries=[name])


def py_name(name):
    return re.sub("[-_.]+","-",name).lower()


def pypi(stage,source,version):
    local=isinstance(source,Path)
    spec=str(source.resolve()) if local else source+("=="+version if version else "")
    site=stage/"site"
    cmd=[sys.executable,"-m","pip","install","--no-compile","--disable-pip-version-check",
         "--no-warn-script-location","--no-input","--target",site]
    if local and source.is_dir():
        # Author code may run for an explicitly selected local source project.
        # Do so in a copy, with no build artefacts added to the original.
        copy=stage.parent/"build"
        shutil.copytree(source,copy,ignore=shutil.ignore_patterns(".git",".venv","__pycache__","*.egg-info",
                                                                 ".rutis","dist","build","target"))
        spec=str(copy)
    else:
        cmd+=["--only-binary=:all:"]
    run(cmd+["--",spec],stage)
    if not local: wanted=source
    elif source.is_dir(): wanted=tomllib.loads((source/"pyproject.toml").read_text(encoding="utf8"))["project"]["name"]
    else: wanted=source.name.split("-")[0]
    dists=[d for d in metadata.distributions(path=[str(site)]) if py_name(d.name)==py_name(wanted)]
    if len(dists)!=1: raise Error(f"missing or ambiguous Python distribution: {wanted}")
    dist=dists[0]
    entries={}
    for entry in dist.entry_points:
        if entry.group!="rutis.plugins": continue
        if entry.name in entries or not re.fullmatch(r"[A-Za-z0-9_][A-Za-z0-9_.-]*",entry.name):
            raise Error(f"invalid or duplicate Python entry point: {entry.name}")
        if any(not part.isidentifier() for part in entry.module.split(".")): raise Error("invalid Python entry module")
        entries[entry.name]=entry.module
    if not entries: raise Error(f"{wanted} has no rutis.plugins entry point. Choose a Python plugin distribution")
    # Only importable modules and metadata ship. Local install paths and
    # scripts generated by pip are not portable deployment inputs.
    for path in site.glob("*.dist-info/direct_url.json"): path.unlink()
    return dict(kind="py",version=dist.version,package=dist.name,entries=sorted(entries),modules=entries,
                python=sys.implementation.cache_tag)


def binary(stage,key,source,version):
    program=stage/languages.program(key)
    program.parent.mkdir(parents=True)
    if isinstance(source,Path):
        if source.is_file():
            # Require an SDK marker before invoking an explicitly trusted binary.
            raw=source.read_bytes()
            if not any(("rutis-"+lang+"-runtime:1").encode() in raw for lang in languages.BINARY):
                raise Error("expected a Go or Swift SDK executable")
            shutil.copy2(source,program)
        else:
            entry="./cmd/"+source.name if (source/"cmd"/source.name/"main.go").exists() else "."
            languages.compile_go(source.resolve(),program,True,entry=entry)
    else:
        env=dict(os.environ,GOWORK="off",GOBIN=str(program.parent))
        run(["go","install",source+"@"+(version or "latest")],stage,env)
        produced=list(program.parent.iterdir())
        if len(produced)!=1: raise Error("expected one Go plugin executable")
        if produced[0]!=program: produced[0].rename(program)
    program.chmod(0o755)
    manifest=decode(run([program,"--rutis-manifest"],stage,capture=True))
    kinds=[lang for lang in languages.BINARY if manifest.get("runtime")==f"rutis-{lang}-runtime:1"]
    if len(kinds)!=1 or manifest.get("manifest",1)!=1 or not manifest.get("plugins"):
        raise Error("unrecognized Go or Swift plugin manifest")
    (program.parent/"manifest.json").write_bytes(encode(manifest))
    return dict(kind=kinds[0],version=version or manifest.get("sdk") or "local",
                entries=sorted(manifest["plugins"]),package=key)


def check_file(path):
    p=PurePosixPath(path)
    if (not path or p.is_absolute() or p.as_posix()!=path or len(path)>768 or
        any(c in path for c in "\\:\0") or any(part in ("",".","..") or part.endswith((" ",".")) or
        re.fullmatch(r"(?i)(?:con|prn|aux|nul|com[0-9]|lpt[0-9])(?:\..*)?",part) for part in p.parts)):
        raise Error(f"invalid package file: {path}")


def check(files):
    if len(files)>MAX_FILES or sum(map(len,files.values()))>MAX_BYTES: raise Error("ecosystem snapshot too large")
    seen=set()
    for file in files:
        check_file(file)
        if file.casefold() in seen: raise Error(f"ambiguous package path: {file}")
        seen.add(file.casefold())


def read_pin(path,pin):
    if not plain(path).is_file(): raise Error(f"missing ecosystem snapshot {path.name}, restore the registry or run upgrade")
    with ZipFile(path) as z:
        members=z.infolist()
        if len(members)>MAX_FILES or sum(m.file_size for m in members)>MAX_BYTES:
            raise Error("ecosystem snapshot too large")
        files={m.filename:z.read(m) for m in members}
        if len(files)!=len(members): raise Error("duplicate file in ecosystem snapshot")
    check(files)
    if digest(files)!=pin["sha256"]: raise Error(f"ecosystem snapshot digest mismatch: {path.name}")
    return files


def open_snapshot(root,store,key,spec,pin,update,frozen):
    ref=spec["from"]
    folder=store/"origins"
    if (frozen or not update) and pin.get("from")==ref:
        if pin.get("platform")!=rust.target(): raise Error(f"{key}: package target changed, run upgrade")
        if pin.get("python",sys.implementation.cache_tag)!=sys.implementation.cache_tag:
            raise Error(f"{key}: Python version changed, run upgrade")
        if not re.fullmatch("[0-9a-f]{64}",pin.get("sha256","")): raise Error("invalid snapshot hash")
        return pin,read_pin(folder/(pin["sha256"]+".zip"),pin)
    if frozen: raise Error(f"{key}: missing ecosystem pin in rutis.lock")
    specifier=named(ref)
    if specifier:
        source_kind,source,ver=specifier
    else:
        if not ref.startswith(("./","../")): raise Error("use an explicit npm:, pypi: or relative source")
        source=plain(root/ref)
        ver=None
        if not source.exists(): raise Error(f"missing plugin source: {ref}")
        if source.suffix==".tgz" or (source/"package.json").is_file(): source_kind="npm"
        elif source.suffix==".whl" or (source/"pyproject.toml").is_file(): source_kind="pypi"
        else: source_kind="binary"
    with tempfile.TemporaryDirectory(prefix="rutis source ") as tmp:
        stage=Path(tmp).resolve()/"package"
        stage.mkdir()
        if source_kind=="npm": record=npm(stage,source,ver)
        elif source_kind=="pypi": record=pypi(stage,source,ver)
        else: record=binary(stage,key,source,ver)
        files={p.relative_to(stage).as_posix():p.read_bytes() for p in tree(stage)}
        if record["kind"]=="py":
            files={k:v for k,v in files.items() if not k.startswith(("site/bin/","site/Scripts/"))}
        check(files)
        record.update({"from":ref,"platform":rust.target(),"sha256":digest(files),"dependencies":{}})
        folder.mkdir(parents=True,exist_ok=True)
        path=folder/(record["sha256"]+".zip")
        if not path.exists():
            with tempfile.TemporaryDirectory(dir=folder) as temp:
                candidate=Path(temp)/"snapshot"
                candidate.write_bytes(archive_bytes(files))
                try: candidate.rename(path)
                except FileExistsError: pass
        read_pin(path,record)
        return record,files


def materialize(name,record,files):
    kind=record["kind"]
    if kind in languages.BINARY:
        prefix="packages/"
    else:
        prefix="origins/"+name+"/"
    for key,data in files.items():
        yield prefix+key,data
    if kind=="py":
        for entry,module in record["modules"].items():
            if not re.fullmatch(r"[A-Za-z0-9_][A-Za-z0-9_.-]*",entry): raise Error("invalid Python entry point")
            path="entries/"+entry+".json"
            check_file(path)
            yield path,encode({"package":name,"module":module,"sha256":record["sha256"]})
    if kind in languages.SCRIPT:
        # The wrapper is the file watched by the host. Change its content
        # when the locked dependency graph changes under an unchanged entry.
        yield prefix+"entry.mjs",("export {default} from './plugin.mjs'\n// "+record["sha256"]+"\n").encode()


def rows(name,record):
    kind=record["kind"]
    if kind=="headers": return []
    if "from" not in record: return [(name,languages.row_name(name,kind,False))]
    if kind in languages.SCRIPT: return [(name,kind+":./.rutis/origins/"+name+"/entry.mjs")]
    entries=record["entries"]
    return [(name if len(entries)==1 else name+"_"+alias(entry),kind+":"+entry) for entry in entries]


def resolve(root,store,dependencies,pins,*,update=False,frozen=False):
    native={}
    records={}
    installed={}
    for name,spec in sorted(dependencies.items()):
        if not isinstance(spec,dict) or "from" not in spec:
            native[name]=spec
            continue
        refresh=update is True or (bool(update) and name in update)
        record,files=open_snapshot(root,store,name,spec,pins.get(name,{}),refresh,frozen)
        records[name]=record
        for path,data in materialize(name,record,files):
            if path in installed: raise Error(f"ambiguous package entry: {path}")
            installed[path]=data
    return native,records,installed
