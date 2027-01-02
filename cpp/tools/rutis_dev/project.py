"""Scaffolding and transactional installation. The host reads normal rutis.json rows."""
import os
import sys
from pathlib import Path
import re
import tempfile
import shutil
from contextlib import contextmanager

from . import rust, languages, origins
from .packages import (API, MANIFEST, Error, Package, decode, digest, encode, manifest,
                       plain, resolve, tree, valid_name, matches)

from .upgrade import CONFIG, LOCK, MANAGED, editing, move, upgrade, write_payload

MARKER = b"Rutis generated package tree v1\n"


class RollbackFailed(Error):
    """The staged originals must survive this edit."""


@contextmanager
def local_stage(root):
    path = Path(tempfile.mkdtemp(prefix=".rutis-stage-", dir=root))
    try:
        yield path
    except RollbackFailed:
        raise
    except BaseException:
        shutil.rmtree(path, ignore_errors=True)
        raise
    else:
        shutil.rmtree(path, ignore_errors=True)


def commit(root, changed, installed=None):
    # Only replace a directory that we created. Keep all previous paths
    # until the final rename has succeeded, including the editable config.
    with local_stage(root) as stage:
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
            write_payload(new, installed, live)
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
            if languages.is_program(name) or name=="bin/"+rust.PROGRAM:
                temp.chmod(0o755)
            items.append((temp,p))
        done=[]
        try:
            for i,(temp,p) in enumerate(items):
                old = stage/f"old-{i}" if p.exists() else None
                if old:
                    move(p, old)
                done.append((temp,p,old))
                move(temp, p)
        except BaseException as apply:
            try:
                for temp,p,old in reversed(done):
                    if p.exists():
                        move(p, temp)
                    if old:
                        move(old, p)
            except BaseException as rollback:
                # Do not allow TemporaryDirectory to delete the last good copy.
                # Keep the original and staged paths together for recovery.
                raise RollbackFailed(f"RollbackFailed: {apply}. Restore failed: {rollback}. Backups kept in {stage}") from rollback
            raise


def template(name,lang,uses=None,listen=None):
    valid_name(name)
    if uses:
        valid_name(uses)
    if listen and not re.fullmatch(r"[a-zA-Z0-9_.-]+",listen):
        raise Error("invalid event name")
    if lang in languages.KINDS:
        return languages.template(name,lang,uses,listen)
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
    if (uses or listen) and kind not in ("py","cpp",*rust.KINDS,*languages.KINDS):
        raise Error("--uses and --listen require a plugin template")
    path.parent.mkdir(parents=True,exist_ok=True)
    with tempfile.TemporaryDirectory(dir=path.parent) as tmp:
        root=Path(tmp)/name
        root.mkdir()
        files={".gitignore":b".rutis/\n.rutis-edit\n.rutis-upgrade/\n.rutis-stage-*/\ndist/\n__pycache__/\n",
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
        move(root, path, create=True)
    print(f"created {name} ({kind})")


def base(sdk):
    return {"managed":MARKER, "include/rutis/module.hpp":sdk.read_bytes()}


def lock(m,records,installed):
    return dict(format=1,sdk=API,dependencies=m["dependencies"],packages=records,tree=digest(installed))


def all_rows(rows,where="rows",depth=0):
    if depth>128: raise Error(f"{where}: group nesting exceeds 128")
    if not isinstance(rows,list): raise Error(f"{where}: expected an array of rows")
    for i,row in enumerate(rows):
        if not isinstance(row,dict): raise Error(f"{where}[{i}]: expected a row object")
        yield row
        if row.get("group"): yield from all_rows(row.get("config",[]),f"{where}[{i}].config",depth+1)


def validate_config(config):
    if not isinstance(config,dict): raise Error("expected a project object")
    runtimes=config.get("runtimes",{})
    if not isinstance(runtimes,dict) or any(not isinstance(r,dict) for r in runtimes.values()):
        raise Error("project runtimes must be an object of runtime settings")
    if not isinstance(config.get("installed",{}),dict): raise Error("invalid installed.from records")
    for row in all_rows(config.get("rows")):
        if "name" in row and not isinstance(row["name"],str): raise Error("expected a string row name")


def sync_rows(config,m,previous,records):
    plugins={name:{"kind":kind} for name,kind in m["plugins"].items()}
    for name,pkg in records.items():
        if name in plugins: raise Error(f"name already in use: {name}")
        if pkg["kind"]!="headers": plugins[name]=pkg
    rows=config["rows"]
    runtimes=config.setdefault("runtimes",{})
    for name,old in previous.items():
        kind=old["kind"]
        if name in records:
            if kind!=records[name]["kind"]: raise Error(f"package kind changed: {name}")
            if origins.rows(name,old)!=origins.rows(name,records[name]):
                raise Error(f"plugin entries changed for {name}. Review the config and remove before replacing")
            continue
        if kind in languages.BINARY:
            opts=runtimes[kind]
            binary=languages.executable(name,False)
            paths=opts.get("binaries",[])
            if binary in paths: paths.remove(binary)
            if not paths:
                opts.pop("binaries",None)
                if "dir" not in opts:
                    if opts: raise Error(f"remove custom {kind} options before removing the last binary")
                    del runtimes[kind]
        for ident,key in origins.rows(name,old):
            for row in list(all_rows(rows)):
                if row.get("name")!=key: continue
                if (row!={"id":ident,"name":key} or not any(row is item for item in rows) or
                        key in config.get("installed",{})):
                    raise Error(f"remove configured row {row.get('id',key)} before removing {name}")
                rows.remove(row)
    bindings=set()
    for name,pkg in plugins.items():
        lang=pkg["kind"]
        opts=runtimes.setdefault(lang,{})
        local=name in m["plugins"]
        if lang in languages.BINARY:
            binary=languages.executable(name,local)
            paths=opts.setdefault("binaries",[])
            if binary not in paths: paths.append(binary)
        elif lang not in languages.SCRIPT:
            opts["packages"]=True
        entries=[(name,languages.row_name(name,lang,True))] if local else origins.rows(name,pkg)
        for ident,key in entries:
            if key in bindings: raise Error(f"ambiguous plugin entry: {key}")
            bindings.add(key)
            if key in config.get("installed",{}):
                raise Error(f"{key} already belongs to installed.from. Use a migration copy first")
            if any(row.get("name")==key for row in all_rows(rows)): continue
            if any(row.get("id")==ident for row in all_rows(rows)):
                raise Error(f"name already in use: {ident}")
            rows.append({"id":ident,"name":key})


class Project:
    def __init__(self, root):
        self.root=root
        if not (root/MANIFEST).is_file():
            raise Error("no rutis.package.json, run new or change directory")
        self.remember()
        self.meta=manifest(self.original[MANIFEST])
        self.config=decode(self.original[CONFIG])
        validate_config(self.config)
        self.old=decode(self.original[LOCK]) if LOCK in self.original else {}
        self.pins=self.old.get("packages",{})
        if not isinstance(self.pins,dict) or any(not isinstance(p,dict) for p in self.pins.values()):
            raise Error("invalid rutis.lock")

    def remember(self):
        self.original={k:(self.root/k).read_bytes() for k in (MANIFEST,CONFIG,LOCK) if plain(self.root/k).is_file()}

    def unchanged(self):
        if any((p.read_bytes() if p.is_file() else None)!=self.original.get(k)
               for k in (MANIFEST,CONFIG,LOCK) for p in [plain(self.root/k)]):
            raise Error("project changed during edit, reload it and retry")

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
        self.unchanged()
        commit(self.root,{**files, MANIFEST:encode(self.meta), CONFIG:encode(self.config)})
        self.remember()
        print(f"created {lang}:{name}")

    def add(self, arg):
        candidate=self.root/arg
        reference=origins.identify(self.root,arg)
        if reference:
            name,spec=reference
        elif candidate.is_dir():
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
        previous=self.meta["dependencies"].get(name)
        if previous is not None and bool(reference)!=(isinstance(previous,dict) and "from" in previous):
            raise Error(f"{name}: package owner changed, remove the old dependency before switching sources")
        self.meta["dependencies"][name]=spec
        return name

    def upgrade(self, item):
        # A bare name refreshes its current source and keeps the requested range.
        if item in self.meta["dependencies"]: return item
        if "@" not in item and not origins.identify(self.root,item) and not (self.root/item).is_dir():
            raise Error(f"not a direct dependency: {item}")
        name=self.add(item)
        if name not in self.old.get("dependencies",{}):
            raise Error(f"not a direct dependency: {name}. Use add first")
        return name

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
            if "from" in package and (package.get("platform")!=rust.target() or
                    package.get("python",sys.implementation.cache_tag)!=sys.implementation.cache_tag):
                raise Error(f"{name}: ecosystem package belongs to another platform or Python, run upgrade")
            if package.get("kind") in (*rust.KINDS,*languages.BINARY) and package.get("platform")!=rust.target():
                label="Rust" if package["kind"] in rust.KINDS else package["kind"]
                raise Error(f"{name}: {label} package is for another platform, run install")
        live=self.root/MANAGED
        files={p.relative_to(live).as_posix():p.read_bytes() for p in tree(live)} if live.is_dir() else {}
        if digest(files)!=self.old.get("tree"):
            raise Error("installed files changed, run install")
        return files

    def install(self,registry,sdk,*,update=False,frozen=False):
        if frozen:
            self.require_lock()
        native,records,managed=origins.resolve(self.root,registry,self.meta["dependencies"],self.pins,
                                                   update=update,frozen=frozen)
        resolved=resolve(self.root,registry,native,self.pins,update)
        installed={**base(sdk),**managed}
        for name,pkg in sorted(resolved.items()):
            if name in records: raise Error(f"ambiguous dependency from different registries: {name}")
            records[name]=pkg.record()
            for key,data in pkg.installed():
                if key in installed:
                    raise Error(f"duplicate installed file: {key}")
                installed[key]=data
        if len({n.casefold() for n in installed})!=len(installed): raise Error("ambiguous installed path")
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
        replacing = any(n in self.pins and self.pins[n] != pkg for n,pkg in records.items())
        self.unchanged()
        live=plain(self.root/MANAGED)
        if live.exists():
            if not plain(live/"managed").is_file() or (live/"managed").read_bytes()!=MARKER:
                raise Error("refusing to replace unmanaged .rutis directory")
            current={p.relative_to(live).as_posix():p.read_bytes() for p in tree(live)}
            changed=digest(current)!=self.old.get("tree")
            if changed:
                extra=sorted(current.keys()-installed.keys())
                if extra:
                    raise Error(f"unrecognized file in .rutis: {extra[0]}. Move it out before installing")
                if not frozen: raise Error("installed files changed, run install --frozen")
            if files or changed or doc.get("tree")!=self.old.get("tree"):
                if LOCK in self.original:
                    upgrade(self,files,installed,records,MARKER,verify=self.meta["kind"]=="app" and replacing,
                            baseline=digest(current))
                else: commit(self.root,files,installed)
        else:
            commit(self.root,files,installed)
        self.remember()
        self.pins=records
        self.old=doc
        self.list()

    def list(self):
        for name,pkg in sorted(self.pins.items()):
            label="direct" if name in self.meta["dependencies"] else "transitive"
            print(f"{name}@{pkg['version']} {pkg['kind']} ({label})")
        print(f"{len(self.pins)} package(s)")
