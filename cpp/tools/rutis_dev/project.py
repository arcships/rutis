"""Scaffolding and transactional installation. The host reads normal rutis.json rows."""
from contextlib import contextmanager
import os
from pathlib import Path
import re
import tempfile

from . import rust
from .packages import (API, MANIFEST, Error, Package, decode, digest, encode, manifest,
                       plain, resolve, tree, valid_name, matches)

LOCK = "rutis.lock"
CONFIG = "rutis.json"
MANAGED = ".rutis"
MARKER = b"Rutis generated package tree v1\n"


@contextmanager
def editing(root):
    guard = root/".rutis-edit"
    try:
        f = guard.open("x")
    except FileExistsError:
        raise Error("project edit in progress, check .rutis-edit")
    try:
        with f:
            f.write(str(os.getpid()))
        yield
    finally:
        guard.unlink(missing_ok=True)


def commit(root, changed, installed=None):
    # Only replace a directory that we created. Keep all previous paths
    # until the final rename has succeeded, including the editable config.
    with tempfile.TemporaryDirectory(prefix=".rutis-stage-",dir=root) as tmp:
        stage = Path(tmp)
        items = []
        if installed is not None:
            live=plain(root/MANAGED)
            if live.exists():
                marker = plain(live/"managed")
                if not marker.is_file() or marker.read_bytes()!=MARKER:
                    raise Error("refusing to replace unmanaged .rutis directory")
                for _ in tree(live):
                    pass
            new=stage/MANAGED
            for name,data in installed.items():
                p=new/name
                p.parent.mkdir(parents=True,exist_ok=True)
                p.write_bytes(data)
                if rust.binary_file(name):
                    p.chmod(0o755)
                prev=live/name
                if prev.is_file() and prev.read_bytes()==data:
                    stat=prev.stat()
                    os.utime(p, ns=(stat.st_atime_ns,stat.st_mtime_ns))
            items.append((new,live))
        for name,data in changed.items():
            p=plain(root/name)
            if p.exists() and p.read_bytes()==data:
                continue
            parent=root
            for part in Path(name).parts[:-1]:
                parent=plain(parent/part)
                parent.mkdir(exist_ok=True)
            temp=stage/name
            temp.parent.mkdir(parents=True,exist_ok=True)
            temp.write_bytes(data)
            if name=="bin/"+rust.PROGRAM:
                temp.chmod(0o755)
            items.append((temp,p))
        done=[]
        try:
            for i,(temp,p) in enumerate(items):
                old = stage/f"old-{i}" if p.exists() else None
                if old:
                    p.replace(old)
                done.append((temp,p,old))
                temp.replace(p)
        except BaseException:
            for temp,p,old in reversed(done):
                if p.exists():
                    p.replace(temp)
                if old:
                    old.replace(p)
            raise


def template(name,lang,uses=None,listen=None):
    valid_name(name)
    if uses:
        valid_name(uses)
    if listen and not re.fullmatch(r"[a-zA-Z0-9_.-]+",listen):
        raise Error("invalid event name")
    if lang in rust.KINDS:
        return rust.template(name,uses,listen,native=lang=="rust-native")
    if lang=="py":
        if listen:
            raise Error("--listen is a C++ template")
        inject = f'["{uses}"]' if uses else "[]"
        call = f'ctx.use("{uses}").next()' if uses else "1"
        return {name+".py":f'''from rutis import define_plugin


def apply(ctx, config):
    class Service:
        async def read(self):
            return {call}

    ctx.provide("{name}", Service())


plugin = define_plugin(apply, inject={inject}, provides={{"{name}": {{"read": "async"}}}})
'''.encode()}
    if uses:
        body = f'''    if (ctx.defining()) ctx.require("{uses}");
    if (ctx.handle("{name}", "read"))
        ctx.reply(ctx.call("{uses}", "next"));'''
    else:
        action = f'''    if (ctx.handle("{name}", "next")) {{
        if (!ctx.arity(0, 1)) return;
        auto delta = ctx.number(ctx.arg_or(0, ctx.integer(1)));
        auto value = ctx.integer(ctx.number(ctx.state()) + delta);
        ctx.save(value);
        ctx.emit("{name}.changed", ctx.args(value));
        ctx.reply(value);
    }}'''
        if listen:
            action = f'''    if (ctx.listen("{listen}"))
        ctx.save(ctx.integer(ctx.number(ctx.state()) + 1));'''
        body = f'''    if (ctx.starting() && !ctx.previous_version())
        ctx.save(ctx.integer(0));
{action}
    if (ctx.handle("{name}", "value"))
        ctx.reply(ctx.state());'''
    return {name+"/plugin.cpp":('#include <rutis/module.hpp>\n\nvoid plugin(rutis::Module& ctx) {\n'
                                 +body+'\n}\n').encode()}


def sample(name,lang,uses):
    if uses:
        return {}
    case={"call":name+(".value" if lang=="cpp" else ".read"),"expect":0 if lang=="cpp" else 1}
    return {"tests/"+name+".json":encode([case])}


def create(path, kind, sdk, uses=None, listen=None):
    name=valid_name(path.name)
    if path.exists() or path.is_symlink():
        raise Error(f"destination already exists: {path}")
    if (uses or listen) and kind not in ("py","cpp",*rust.KINDS):
        raise Error("choose --kind cpp, py, rust or rust-native for a plugin template")
    path.parent.mkdir(parents=True,exist_ok=True)
    with tempfile.TemporaryDirectory(dir=path.parent) as tmp:
        root=Path(tmp)/name
        root.mkdir()
        files={".gitignore":b".rutis/\n.rutis-edit\n.rutis-stage-*/\ndist/\n__pycache__/\n",
               "compile_flags.txt":b"-std=c++20\n-I.rutis/include\n"}
        plugins={}
        if kind=="headers":
            files["include/step.hpp"]=(f"#ifndef {name.upper()}_STEP_HPP\n#define {name.upper()}_STEP_HPP\n"
                                       f"inline int {name}_step() {{ return 1; }}\n#endif\n").encode()
        elif kind!="app":
            files.update(template(name,kind,uses,listen))
            files.update(sample(name,kind,uses))
            plugins[name]=kind
        m=dict(format=1,sdk=API,name=name,kind=kind,version="1.0.0",plugins=plugins,dependencies={})
        config=dict(format=1,rows=[],runtimes={},observability={"mode":"metrics"})
        sync_rows(config,m,{},{})
        commit(root, {**files,MANIFEST:encode(m),CONFIG:encode(config),
                      LOCK:encode(lock(m,{},base(sdk)))}, base(sdk))
        root.rename(path)
    print(f"created {name} ({kind})")


def base(sdk):
    return {"managed":MARKER, "include/rutis/module.hpp":sdk.read_bytes()}


def lock(m,records,installed):
    return dict(format=1,sdk=API,dependencies=m["dependencies"],packages=records,tree=digest(installed))


def sync_rows(config,m,previous,records):
    plugins=dict(m["plugins"])
    for name,pkg in records.items():
        if name in plugins:
            raise Error(f"name already in use: {name}")
        if pkg["kind"]!="headers":
            plugins[name]=pkg["kind"]
    rows=config["rows"]
    for name,old in previous.items():
        kind=old["kind"]
        if name in records and kind!=records[name]["kind"]:
            raise Error(f"package kind changed: {name}")
        if name not in records and kind!="headers":
            for row in rows[:]:
                if row.get("name")==kind+":"+name:
                    if row!={"id":name,"name":kind+":"+name}:
                        raise Error(f"remove configured row {row['id']} before removing {name}")
                    rows.remove(row)
    for name,lang in plugins.items():
        config.setdefault("runtimes",{}).setdefault(lang,{})["packages"]=True
        if any(row.get("name")==lang+":"+name for row in rows):
            continue
        if any(row.get("id")==name for row in rows):
            raise Error(f"name already in use: {name}")
        rows.append({"id":name,"name":lang+":"+name})


class Project:
    def __init__(self, root):
        self.root=root
        if not (root/MANIFEST).is_file():
            raise Error("no rutis.package.json, run new or change directory")
        self.meta=manifest(plain(root/MANIFEST).read_bytes())
        self.config=decode(plain(root/CONFIG).read_bytes())
        self.old=decode(plain(root/LOCK).read_bytes()) if plain(root/LOCK).is_file() else {}
        self.pins=self.old.get("packages",{})
        if not isinstance(self.pins,dict):
            raise Error("invalid rutis.lock")

    def plugin(self, name, lang, uses=None, listen=None):
        if self.meta["kind"]!="app":
            raise Error("add plugins inside an app")
        files=template(name,lang,uses,listen)
        if (name in self.pins or name in self.meta["plugins"] or
                any((self.root/k).exists() for k in (name,name+".py",name+".cpp"))):
            raise Error(f"name already in use: {name}")
        for path,data in sample(name,lang,uses).items():
            if not (self.root/path).exists():
                files[path]=data
        self.meta["plugins"][name]=lang
        sync_rows(self.config,self.meta,self.pins,self.pins)
        commit(self.root,{**files, MANIFEST:encode(self.meta), CONFIG:encode(self.config)})
        print(f"created {lang}:{name}")

    def add(self, arg):
        candidate=self.root/arg
        if candidate.is_dir():
            pkg=Package.local(candidate)
            name=pkg.meta["name"]
            spec={"path":Path(os.path.relpath(candidate,self.root)).as_posix()}
        else:
            name,sep,spec=arg.partition("@")
            valid_name(name)
            if not sep:
                spec="*"
            matches((0,0,0),spec)
        if name in self.meta["plugins"] or name==self.meta["name"]:
            raise Error(f"name already in use: {name}")
        self.meta["dependencies"][name]=spec

    def remove(self,name):
        if self.meta["dependencies"].pop(name,None) is None:
            raise Error(f"not a direct dependency: {name}")

    def require_lock(self):
        if (self.old.get("format")!=1 or self.old.get("sdk")!=API or
                self.old.get("dependencies")!=self.meta["dependencies"]):
            raise Error("stale rutis.lock, run install")

    def verified(self):
        self.require_lock()
        for name,package in self.pins.items():
            if package.get("kind") in rust.KINDS and package.get("platform")!=rust.target():
                raise Error(f"{name}: Rust package is for another platform, run install")
        live=self.root/MANAGED
        files={p.relative_to(live).as_posix():p.read_bytes() for p in tree(live)} if live.is_dir() else {}
        if digest(files)!=self.old.get("tree"):
            raise Error("installed files changed, run install")
        return files

    def install(self,registry,sdk,*,update=False,frozen=False):
        if frozen:
            self.require_lock()
        resolved=resolve(self.root,registry,self.meta["dependencies"],self.pins,update)
        installed=base(sdk)
        records={}
        for name,pkg in sorted(resolved.items()):
            records[name]=pkg.record()
            for key,data in pkg.installed():
                if key in installed:
                    raise Error(f"duplicate installed file: {key}")
                installed[key]=data
        doc=lock(self.meta,records,installed)
        if frozen and doc!=self.old:
            raise Error("frozen install would change rutis.lock")
        sync_rows(self.config,self.meta,self.pins,records)
        files={}
        for key,obj in ((MANIFEST,self.meta),(LOCK,doc),(CONFIG,self.config)):
            if not (self.root/key).exists() or decode((self.root/key).read_bytes())!=obj:
                files[key]=encode(obj)
        if frozen and files:
            raise Error("frozen install would change project configuration")
        commit(self.root,files,installed)
        self.pins=records
        self.old=doc
        self.list()

    def list(self):
        for name,pkg in sorted(self.pins.items()):
            label="direct" if name in self.meta["dependencies"] else "transitive"
            print(f"{name}@{pkg['version']} {pkg['kind']} ({label})")
        print(f"{len(self.pins)} package(s)")
