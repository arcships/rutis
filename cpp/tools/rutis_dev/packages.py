"""Trusted source packages. Resolve and verify in memory before touching a project."""
from dataclasses import dataclass
import hashlib
import io
import json
from pathlib import Path
import re
from . import rust, languages
from zipfile import ZipFile, ZipInfo, ZIP_DEFLATED

API = 1
MANIFEST = "rutis.package.json"
VERSION = r"(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)"
KINDS = ("cpp", "py", "headers", *rust.KINDS, *languages.KINDS)
NATIVE = (*languages.BINARY,*rust.KINDS)
LIMIT = 32 * 1024 * 1024


class Error(Exception):
    pass


def encode(value):
    return (json.dumps(value, ensure_ascii=False, sort_keys=True, indent=2) + "\n").encode()


def decode(data):
    def unique(pairs):
        obj = dict(pairs)
        if len(obj) != len(pairs):
            raise Error("duplicate JSON field")
        return obj
    result = json.loads(data, object_pairs_hook=unique)
    if not isinstance(result, dict):
        raise Error("expected a JSON object")
    return result


def valid_name(name):
    if (not isinstance(name, str) or not re.fullmatch(r"[a-z][a-z0-9_]{0,62}", name)
            or name in {"rutis", "con", "prn", "aux", "nul", "include", "dist", "bin"}
            or re.fullmatch(r"(?:com|lpt)[0-9]", name)):
        raise Error(f"invalid package name: {name}")
    return name


def version(value):
    match = re.fullmatch(VERSION, str(value))
    if not match:
        raise Error(f"invalid version: {value}")
    return tuple(map(int, match.groups()))


def matches(v, spec):
    if spec == "*":
        return True
    prefix = spec[:1]
    minimum = version(spec[1:] if prefix in ("^", "~") else spec)
    if prefix == "~":
        return v >= minimum and v[:2] == minimum[:2]
    if prefix == "^":
        keep = 1 if minimum[0] else 2 if minimum[1] else 3
        return v >= minimum and v[:keep] == minimum[:keep]
    return v == minimum


def manifest(data):
    m = decode(data)
    name = valid_name(m.get("name"))
    version(m.get("version"))
    if m.get("format") != 1 or m.get("sdk") != API:
        raise Error(f"incompatible package format or SDK: {name}")
    if m.get("kind") not in (*KINDS, "app"):
        raise Error(f"unsupported package kind: {name}")
    plugins = m.get("plugins")
    if not isinstance(plugins, dict) or not isinstance(m.get("dependencies"), dict):
        raise Error(f"invalid package metadata: {name}")
    for plugin, lang in plugins.items():
        valid_name(plugin)
        if lang not in ("py", "cpp", *rust.KINDS, *languages.KINDS):
            raise Error(f"unsupported plugin language: {lang}")
    if m["kind"] != "app" and plugins != ({} if m["kind"] == "headers" else {name:m["kind"]}):
        raise Error(f"expected one exported module for {name}")
    for dep, spec in m["dependencies"].items():
        valid_name(dep)
        if isinstance(spec, dict):
            if set(spec)=={"from"} and m["kind"]=="app" and isinstance(spec["from"],str) and spec["from"]:
                continue
            if set(spec) != {"path"} or not isinstance(spec["path"],str) or not spec["path"]:
                raise Error(f"invalid path dependency: {dep}")
        elif isinstance(spec, str):
            matches((0,0,0), spec)
        else:
            raise Error(f"invalid dependency: {dep}")
    return m


def safe_path(path):
    if (not path or len(path)>512 or any(
            part in ("", ".", "..") or part.endswith(".") or
            not re.fullmatch(r"[a-zA-Z0-9_][a-zA-Z0-9_.+-]*", part) or
            re.fullmatch(r"(?i)(?:con|prn|aux|nul|com[0-9]|lpt[0-9])(?:\..*)?",part)
            for part in path.split("/"))):
        raise Error(f"invalid package file: {path}")


def plain(path):
    if path.is_symlink() or path.is_junction():
        raise Error(f"links are not package files: {path}")
    return path


def tree(root):
    plain(root)
    for path in root.iterdir():
        if plain(path).is_dir():
            yield from tree(path)
        elif path.is_file():
            yield path
        else:
            raise Error(f"invalid file: {path}")


def sources(root, m):
    """Allowlist source trees. Never recursively ship the application root."""
    files = {}
    for name, lang in m["plugins"].items():
        if lang in languages.KINDS:
            files.update(languages.artifacts(root,name,lang))
            continue
        if lang in rust.KINDS:
            files.update(rust.artifacts(root,name,lang))
            continue
        key = name+".py" if lang == "py" else name+"/plugin.cpp"
        if not plain(root/key).is_file():
            raise Error(f"missing plugin source: {key}")
        if lang == "py":
            files[key] = (root/key).read_bytes()
    dirs = [name for name, lang in m["plugins"].items() if lang == "cpp"]
    if m["kind"] not in rust.KINDS and plain(root/"include").is_dir():
        dirs.append("include")
    for directory in dirs:
        for p in tree(root/directory):
            if p.suffix in (".cpp",".hpp",".h",".inc",".inl",".hh"):
                key = p.relative_to(root).as_posix()
                safe_path(key)
                files[key] = p.read_bytes()
    if m["kind"] == "headers" and not files:
        raise Error("header package has no public headers")
    return files


def digest(files):
    hasher = hashlib.sha256()
    for name, content in sorted(files.items()):
        hasher.update(name.encode()+b"\0"+hashlib.sha256(content).digest())
    return hasher.hexdigest()


def archive_bytes(files):
    output = io.BytesIO()
    with ZipFile(output, "w") as target:
        for name, data in sorted(files.items()):
            target.writestr(ZipInfo(name), data, compress_type=ZIP_DEFLATED)
    return output.getvalue()


@dataclass
class Package:
    meta: dict
    files: dict
    origin: str = ""

    def __post_init__(self):
        m = self.meta
        name, kind = m["name"], m["kind"]
        if kind == "app":
            raise Error("use bundle for an application")
        if any(isinstance(dep,dict) for dep in m["dependencies"].values()):
            raise Error(f"{name}: package dependencies must use registry versions")
        if len(self.files)>1024 or sum(map(len,self.files.values()))>LIMIT:
            raise Error(f"package too large: {name}")
        seen = set()
        for key in self.files:
            safe_path(key)
            if key.lower() in seen:
                raise Error(f"duplicate package file: {key}")
            seen.add(key.lower())
            if key in (MANIFEST, "LICENSE", "LICENSE.md"):
                continue
            if kind in languages.BINARY and key in (languages.program(name),name+"/bin/manifest.json"):
                continue
            if kind in languages.SCRIPT and key in (name+"/plugin.mjs",name+"/sdk/index.mjs",
                                                       name+"/sdk/advanced.mjs",name+"/sdk/values.mjs"):
                continue
            if kind in rust.KINDS:
                if rust.dynamic_std(kind) and key.startswith(name+"/bin/") and rust.std_name(key.removeprefix(name+"/bin/")):
                    continue
                if key not in {f"{name}/bin/{k}" for k in (rust.filename(kind),"manifest.json","NOTICES.txt")}:
                    raise Error(f"unexpected Rust package file: {key}")
                continue
            if kind=="py" and key==name+".py":
                continue
            if ((key.startswith("include/") or (kind=="cpp" and key.startswith(name+"/")))
                    and Path(key).suffix in (".cpp",".hpp",".h",".inc",".inl",".hh")):
                continue
            raise Error(f"unexpected package file: {key}")
        if kind in rust.KINDS:
            prefix=name+"/bin/"
            if not all(prefix+k in self.files for k in (rust.filename(kind),"manifest.json","NOTICES.txt")):
                raise Error(f"incomplete Rust package: {name}")
            runtime = {k[len(prefix):]: v for k, v in self.files.items()
                       if k.startswith(prefix) and rust.std_name(k[len(prefix):])}
            rust.validate(name, decode(self.files[prefix+"manifest.json"]),
                          self.files[prefix+rust.filename(kind)], kind, runtime)
        elif kind in languages.BINARY:
            if name+"/bin/manifest.json" not in self.files or languages.program(name) not in self.files:
                raise Error(f"incomplete {kind} package: {name}")
            languages.validate(name,kind,decode(self.files[name+"/bin/manifest.json"]),self.files[languages.program(name)])
        elif kind in languages.SCRIPT:
            for file in ("plugin.mjs","sdk/index.mjs","sdk/advanced.mjs","sdk/values.mjs"):
                if name+"/"+file not in self.files: raise Error(f"incomplete {kind} package: {name}")
        elif kind=="headers":
            if not any(k.startswith("include/") for k in self.files):
                raise Error(f"missing headers: {name}")
        elif (name+".py" if kind=="py" else name+"/plugin.cpp") not in self.files:
            raise Error(f"missing entry: {name}")

    @classmethod
    def local(cls, root, origin=""):
        m = manifest(plain(root/MANIFEST).read_bytes())
        files = sources(root, m)
        files[MANIFEST] = encode(m)
        for key in ("LICENSE","LICENSE.md"):
            if plain(root/key).is_file():
                files[key]=(root/key).read_bytes()
        return cls(m,files,origin)

    @classmethod
    def read(cls, path):
        with ZipFile(plain(path)) as z:
            members = z.infolist()
            if len(members)>1024 or sum(f.file_size for f in members)>LIMIT:
                raise Error(f"package too large: {path.name}")
            files = {}
            for f in members:
                safe_path(f.filename)
                if f.filename in files or (f.external_attr>>28)==10:
                    raise Error(f"invalid archive member: {f.filename}")
                files[f.filename] = z.read(f)
        if MANIFEST not in files:
            raise Error(f"missing {MANIFEST}")
        return cls(manifest(files[MANIFEST]), files)

    def record(self):
        record = {k:self.meta[k] for k in ("version","kind","dependencies")}
        record["sha256"]=digest(self.files)
        if self.meta["kind"] in rust.KINDS:
            info=decode(self.files[self.meta["name"]+"/bin/manifest.json"])
            extra=("moduleApi","stateVersion") if self.meta["kind"]=="rust-native" else ("protocol",)
            for key in ("platform","binarySha256","cargoLockSha256","pluginApi",*extra):
                record[key]=info[key]
        if self.meta["kind"] in languages.BINARY:
            info=decode(self.files[self.meta["name"]+"/bin/manifest.json"])
            for key in ("platform","binarySha256","sourceSha256"):
                record[key]=info[key]
        if self.origin:
            record["path"]=self.origin
        return record

    def installed(self):
        name=self.meta["name"]
        for key, data in self.files.items():
            if key.startswith("include/"):
                yield "include/pkg/"+name+"/"+key[8:],data
            elif key in (MANIFEST,"LICENSE","LICENSE.md"):
                yield "metadata/"+name+"/"+key,data
            else:
                yield "packages/"+key,data


def publish(root, registry):
    pkg = Package.local(root)
    m = pkg.meta
    registry.mkdir(parents=True, exist_ok=True)
    tag = rust.suffix() if m["kind"] in NATIVE else ""
    path = registry/f"{m['name']}-{m['version']}{tag}.rutispkg"
    payload = archive_bytes(pkg.files)
    try:
        with path.open("xb") as f:
            f.write(payload)
    except FileExistsError:
        raise Error(f"version already published: {path.name}")
    print(f"published {m['name']}@{m['version']}")


class Conflict(Error):
    pass


def resolve(root, registry, dependencies, pins, update=False):
    """Backtrack on diamond conflicts, preferring locked versions for install."""
    cache = {}

    def candidates(name, specs):
        old = pins.get(name, {})
        refresh=update is True or (bool(update) and name in update)
        source = dependencies.get(name)
        origin = source["path"] if isinstance(source,dict) else ""
        if origin:
            pkg = Package.local(root/origin, origin)
            options = {version(pkg.meta["version"]):pkg}
        else:
            options = {}
            for path in registry.glob(name+"-*.rutispkg"):
                number = path.stem[len(name)+1:].removesuffix(rust.suffix())
                if re.fullmatch(VERSION,number):
                    v=version(number)
                    if v in options:
                        raise Error(f"ambiguous package: {name}@{number}")
                    options[v]=path
        for v in sorted(options, key=lambda v: (not refresh and ".".join(map(str,v))==old.get("version"),v), reverse=True):
            if not all(matches(v,spec) for spec in specs):
                continue
            pkg=options[v]
            if isinstance(pkg,Path):
                if pkg not in cache:
                    cache[pkg] = Package.read(pkg)
                tagged=pkg.stem.endswith(rust.suffix())
                pkg=cache[pkg]
                if tagged!=(pkg.meta["kind"] in NATIVE):
                    raise Error(f"wrong platform tag: {name}")
            if pkg.meta["name"]!=name or version(pkg.meta["version"])!=v:
                raise Error(f"package identity mismatch: {name}")
            if old.get("version")==pkg.meta["version"] and old.get("path","")==origin and old!=pkg.record():
                if not origin or not refresh:
                    raise Error(f"package contents changed: {name}@{pkg.meta['version']}")
            yield pkg

    def search(selected, needs):
        for name,pkg in selected.items():
            if not all(matches(version(pkg.meta["version"]),spec) for spec in needs[name]):
                raise Conflict(f"no compatible package: {name} ({', '.join(needs[name])})")
        name = next((n for n in sorted(needs) if n not in selected),None)
        if name is None:
            checked=set()
            def visit(n, path):
                if n in path:
                    raise Conflict("dependency cycle: "+" -> ".join((*path,n)))
                if n not in checked:
                    for child in selected[n].meta["dependencies"]:
                        visit(child, (*path,n))
                    checked.add(n)
            for n in selected:
                visit(n, ())
            return selected
        if len(selected)>=128:
            raise Error("too many packages")
        failure = None
        for pkg in candidates(name,needs[name]):
            more = dict(needs)
            for dep, spec in pkg.meta["dependencies"].items():
                more[dep] = [*more.get(dep,()),spec]
            try:
                return search({**selected,name:pkg},more)
            except Conflict as exc:
                failure=exc
        raise failure or Conflict(f"no compatible package: {name} ({', '.join(needs[name])})")

    return search({}, {n:["*" if isinstance(s,dict) else s] for n,s in dependencies.items()})
