"""Migrate an existing installed.from project into a fresh, independently runnable tree."""
from pathlib import Path
from collections import defaultdict
import hashlib
import re
import shutil
import subprocess
import tempfile
import tomllib

from . import delivery, languages, origins
from .packages import API, MANIFEST, Error, decode, encode, plain
from .project import Project, all_rows, validate_config
from .upgrade import CONFIG, HOSTS, JOURNAL, LOCK, MANAGED, move

REPORT="rutis.migration.json"
EXCLUDE={".git",".venv","__pycache__","node_modules",".build",".swiftpm"}


def fingerprint(root,dest=None):
    """Copy regular project data. Never follow a link into another project."""
    hashes={}
    def walk(directory):
        if dest: (dest/directory.relative_to(root)).mkdir(exist_ok=True)
        for p in directory.iterdir():
            if p.name in EXCLUDE or (directory==root and p.name in (HOSTS,".rutis-edit")): continue
            if directory==root and (p.name.startswith(".rutis-stage-") or
                    p.name in (MANIFEST,LOCK,MANAGED,JOURNAL,REPORT)):
                raise Error(f"mixed project ownership or pending upgrade: {p.name}. Migrate a clean legacy copy")
            plain(p)
            if p.is_dir(): walk(p)
            elif p.is_file():
                key=p.relative_to(root)
                target=dest/key if dest else p
                if dest: shutil.copy2(p,target)
                with target.open("rb") as f:
                    hashes[key.as_posix()]=hashlib.file_digest(f,"sha256").hexdigest()
            else: raise Error(f"unsupported project file: {p}")
    walk(root)
    return hashes


def identity(spec):
    parsed=origins.named(spec)
    if not parsed: return None
    kind,name,_=parsed
    return kind,origins.py_name(name) if kind=="pypi" else name


def exact_version(kind,value):
    if not isinstance(value,str): return False
    if kind=="pypi": return bool(re.fullmatch(r"[0-9][0-9A-Za-z.+_-]*",value))
    return bool(re.fullmatch(("v" if kind=="go" else "")+r"[0-9]+\.[0-9]+\.[0-9]+(?:[-+][A-Za-z0-9_.+-]+)?",value))


def runtime_root(root,config,key,kind):
    settings=config.get("runtimes",{}).get("bun" if key.startswith("bun:") else
            {"pypi":"py","npm":"node","go":"go"}[kind],{})
    base=(root/settings.get("project",".")).resolve()
    if not base.is_relative_to(root): raise Error("project directory escapes the migration copy")
    return base


def locked(root,config,key,kind,name):
    base=runtime_root(root,config,key,kind)
    if kind=="npm" and (base/"package-lock.json").is_file():
        lock=decode((base/"package-lock.json").read_bytes())
        record=lock.get("packages",{}).get("node_modules/"+name,lock.get("dependencies",{}).get(name,{}))
        return record.get("version")
    if kind=="pypi" and (base/"uv.lock").is_file():
        lock=tomllib.loads((base/"uv.lock").read_text(encoding="utf8"))
        versions={p.get("version") for p in lock.get("package",[]) if origins.py_name(p["name"])==origins.py_name(name)}
        if len(versions)==1: return versions.pop()
    return None


def resolve_sources(root,config,pins):
    overrides={}
    for pin in pins:
        parsed=origins.named(pin)
        if not parsed or not exact_version(parsed[0],parsed[2]):
            raise Error(f"--pin needs a source with an exact version: {pin}")
        ident=identity(pin)
        if ident in overrides: raise Error(f"duplicate --pin for {pin}")
        overrides[ident]=parsed[2]
    by_source=defaultdict(set)
    records=config.get("installed",{})
    if not isinstance(records,dict): raise Error("invalid installed.from records")
    for key,item in records.items():
        if not isinstance(item,dict) or set(item)!={"from"} or not isinstance(item["from"],str):
            raise Error(f"invalid installed.{key}.from")
        by_source[item["from"]].add(key)
    deps={}
    old={}
    for ref,keys in by_source.items():
        named=origins.named(ref)
        if named:
            kind,name,ver=named
            override=overrides.pop(identity(ref),None)
            if override and ver and ver!=override: raise Error(f"--pin conflicts with {ref}")
            resolved=locked(root,config,sorted(keys)[0],kind,name)
            version=ver or override or resolved
            if resolved and version!=resolved:
                raise Error(f"{name}: selected {version} conflicts with locked {resolved}. Reconcile the source lock before migration")
            if not exact_version(kind,version):
                raise Error(f"missing exact version for {ref}. Pass --pin {kind}:{name}@VERSION")
            ref=kind+":"+name+"@"+version
        elif not ref.startswith("./") or not (root/ref).resolve().is_relative_to(root):
            raise Error(f"unsupported migration source {ref}. Place a versioned artifact inside the copy first")
        owner=origins.identify(root,ref)
        if not owner: raise Error(f"unrecognized installed.from source: {ref}")
        name,spec=owner
        if name in deps: raise Error(f"two installed.from sources map to {name}. Rename one before migration")
        deps[name]=spec
        old[name]=keys
    if overrides: raise Error("unused --pin: "+", ".join(b for _,b in sorted(overrides)))
    return deps,old


def verify_resolution(root,config,entries,records,managed):
    """Check available original lock evidence before committing the new copy."""
    checked={}
    for key,record in records.items():
        parsed=origins.named(record["from"])
        if not parsed: continue
        kind,name,version=parsed
        if record["version"]!=version:
            raise Error(f"{name}: resolved {record['version']} instead of locked {version}")
        base=runtime_root(root,config,sorted(entries[key])[0],kind)
        evidence=checked[key]={"package":name,"version":version,"integrity":[]}
        if kind!="npm" or not (base/"package-lock.json").is_file(): continue
        original=decode((base/"package-lock.json").read_bytes())
        current=decode(managed["origins/"+key+"/package-lock.json"])
        # Verify matching transitive records as well. A v1 lock has a
        # different layout, so only compare its direct dependencies.
        previous=original.get("packages")
        if previous is None:
            previous={"node_modules/"+k:v for k,v in original.get("dependencies",{}).items()}
        if not isinstance(previous,dict): raise Error("invalid package-lock.json packages")
        for path,mapped in current.get("packages",{}).items():
            if not path or path not in previous: continue
            before=previous[path]
            if not isinstance(before,dict): raise Error("invalid package-lock.json entry "+path)
            if before.get("version") and before["version"]!=mapped.get("version"):
                raise Error(f"{path}: npm version differs from package-lock.json")
            if before.get("integrity"):
                if before["integrity"]!=mapped.get("integrity"):
                    raise Error(f"{path}: npm integrity differs from package-lock.json")
                evidence["integrity"].append(path)
    return checked


def remap(doc,old,records):
    changes={}
    for name,keys in old.items():
        info=records[name]
        kind=info["kind"]
        if kind in languages.SCRIPT:
            expected=("bun:" if kind=="bun" else "")+info["package"]
            if keys not in ({expected},{"node:"+expected} if kind=="node" else {expected}):
                raise Error(f"installed entry mismatch for {name}, expected {expected}")
            changes[next(iter(keys))]=origins.rows(name,info)[0][1]
        else:
            defined={entry for _,entry in origins.rows(name,info)}
            if defined!=keys:
                raise Error(f"installed entries changed for {name}. Reconcile the rows before migration")
            changes.update((key,key) for key in keys)
    seen=set()
    for row in all_rows(doc.get("rows",[])):
        name=row.get("name")
        if name in changes:
            row["name"]=changes[name]
            seen.add(name)
        elif name in changes.values():
            raise Error(f"migration would take ownership of an existing row: {name}")
    if seen!=changes.keys():
        raise Error("installed records without rows: "+", ".join(sorted(changes.keys()-seen)))
    doc.pop("installed",None)
    return changes


def migrate(root,dest,store,pins):
    dest=plain(dest).resolve()
    store=store.resolve()
    if dest.is_relative_to(root) or store.is_relative_to(root) or store.is_relative_to(dest):
        raise Error("choose a separate destination and registry outside the source project")
    if dest.exists(): raise Error(f"destination already exists: {dest}")
    if not plain(root/CONFIG).is_file(): raise Error("expected a legacy project with rutis.json")
    dest.parent.mkdir(parents=True,exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".rutis-migration-",dir=dest.parent) as tmp:
        stage=Path(tmp)/"project"
        proof=fingerprint(root,stage)
        doc=decode((stage/CONFIG).read_bytes())
        if doc.get("format")!=1 or not isinstance(doc.get("rows"),list):
            raise Error("migration requires a format 1 rows document")
        validate_config(doc)
        deps,old=resolve_sources(stage,doc,pins)
        _,records,managed=origins.resolve(stage,store,deps,{})
        resolved=verify_resolution(stage,doc,old,records,managed)
        del managed
        changes=remap(doc,old,records)
        name=origins.alias(dest.name)
        if name in deps: raise Error(f"application and plugin name collide: {name}")
        meta=dict(format=1,sdk=API,name=name,kind="app",version="1.0.0",plugins={},dependencies=deps)
        (stage/MANIFEST).write_bytes(encode(meta))
        (stage/CONFIG).write_bytes(encode(doc))
        project=Project(stage)
        project.pins=records
        project.install(store,delivery.SDK)
        project.verified()
        # Never execute a plugin, start a listener, or mutate live data while copying.
        result=delivery.run(stage,"normalize",stdout=subprocess.DEVNULL,stderr=subprocess.PIPE,timeout=30,check_exit=False)
        if result.returncode:
            raise Error("migration config rejected: "+result.stderr.decode("utf8",errors="replace").strip())
        if fingerprint(root)!=proof: raise Error("source changed during migration. Retry on a stopped copy")
        report=dict(format=1,sourceFiles=proof,bindings=changes,verified=resolved,excluded=sorted(EXCLUDE),
                    lockSha256=hashlib.sha256((stage/LOCK).read_bytes()).hexdigest())
        (stage/REPORT).write_bytes(encode(report))
        move(stage,dest,create=True)
    print(f"migrated {len(changes)} installed entries into {dest.name}")
    print("source unchanged. Run verify and test in the copy before switching services")
