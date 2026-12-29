"""Rust author tools. Only build() invokes Cargo. Consumers need only artifact bytes."""
from pathlib import Path
import hashlib
import json
import os
import platform
import re
import shutil
import subprocess
import tomllib
import sys

HOME = Path(__file__).resolve().parents[2]
KINDS = ("rust", "rust-native")
LIBRARY = "plugin" + {"win32":".dll", "darwin":".dylib"}.get(sys.platform, ".so")
PROGRAM = "plugin.exe" if os.name == "nt" else "plugin"


def target():
    system = {"darwin": "macos"}.get(platform.system().lower(), platform.system().lower())
    cpu = platform.machine().lower()
    cpu = {"amd64": "x86_64", "arm64": "aarch64"}.get(cpu, cpu)
    if system == "linux":
        cpu += "-musl" if platform.libc_ver()[0] == "musl" or (
            not platform.libc_ver()[0] and any(Path("/lib").glob("ld-musl-*.so*"))
        ) else "-gnu"
    return f"{system}/{cpu}"


def suffix():
    return "-" + target().replace("/", "-")


def filename(kind):
    return LIBRARY if kind=="rust-native" else PROGRAM


def binary_file(key):
    return key.endswith("/bin/" + PROGRAM)


def template(name, uses=None, listen=None, *, native=False):
    sdk = HOME/"rust-sdk"
    files = {}
    for path in ("src/lib.rs", "src/native.rs", "src/wire.rs", "Cargo.toml", "LICENSE"):
        files[f"{name}/sdk/{path}"] = (sdk/path).read_bytes()
    files[f"{name}/Cargo.toml"] = f'''[package]
name = "rutis-{name}"
version = "1.0.0"
edition = "2021"
rust-version = "1.88"

[workspace]
exclude = ["sdk"]

[dependencies]
rutis-plugin = {{ path = "sdk" }}
unicode-segmentation = "1.13"
'''.encode()
    files[f"{name}/.gitignore"] = b"/target/\n/bin/\n"
    inject = f'.require("{uses}")' if uses else ""
    listener = f'.on("{listen}")' if listen else ""
    method = f'ctx.call("{uses}", "next", json!([]))' if uses else "Ok(json!(1))"
    if native:
        files[f"{name}/Cargo.toml"] += b'\n[lib]\ncrate-type = ["cdylib"]\n'
        files[f"{name}/src/lib.rs"] = native_source(name,inject,listener,method).encode()
        return files
    event = '''
    fn event(&self, _ctx: &Context, _name: &str, _args: &[Value]) -> Result<Value> {
        self.calls.fetch_add(1, Ordering::Relaxed);
        Ok(Value::Null)
    }
''' if listen else ""
    files[f"{name}/src/main.rs"] = f'''use rutis_plugin::{{json, serve, Context, Definition, Plugin, Result, Value}};
use std::sync::atomic::{{AtomicU64, Ordering}};
use unicode_segmentation::UnicodeSegmentation;

struct TextKit {{
    calls: AtomicU64,
}}

impl Plugin for TextKit {{
    fn define() -> Definition {{
        Definition::new("{name}"){inject}{listener}
            .provide("{name}", &["read", "measure", "calls", "pid"])
    }}

    fn load(_ctx: &Context, _config: Value) -> Result<Self> {{
        Ok(Self {{ calls: AtomicU64::new(0) }})
    }}

    fn call(&self, {"ctx" if uses else "_ctx"}: &Context, _service: &str, method: &str, args: &[Value]) -> Result<Value> {{
        match method {{
            "read" => {method},
            "measure" => {{
                let text = args.first().and_then(Value::as_str).ok_or("expected text")?;
                self.calls.fetch_add(1, Ordering::Relaxed);
                Ok(json!(text.graphemes(true).count()))
            }}
            "calls" => Ok(json!(self.calls.load(Ordering::Relaxed))),
            "pid" => Ok(json!(std::process::id())),
            _ => Err("unknown method".into()),
        }}
    }}
{event}}}

fn main() -> Result<()> {{
    serve::<TextKit>()
}}
'''.encode()
    return files


def native_source(name,inject,listener,method):
    event = '''
    fn event(ctx: &NativeContext, _name: &str, _args: &[Value]) -> Result<Value> {
        Self::record(ctx)?;
        Ok(Value::Null)
    }
''' if listener else ""
    return f'''use rutis_plugin::{{export_native, json, Definition, NativeContext, NativePlugin, Result, Value}};
use unicode_segmentation::UnicodeSegmentation;

struct TextKit;

impl TextKit {{
    fn record(ctx: &NativeContext) -> Result<()> {{
        let mut state = ctx.state()?;
        let count = state["calls"].as_u64().ok_or("invalid count")?;
        state["calls"] = json!(count + 1);
        ctx.save(state)
    }}
}}

impl NativePlugin for TextKit {{
    const STATE_VERSION: u32 = 1;

    fn define() -> Definition {{
        Definition::new("{name}"){inject}{listener}
            .provide("{name}", &["read", "measure", "calls", "pid"])
    }}

    fn migrate(previous: u32, state: Value) -> Result<Value> {{
        match previous {{
            0 => Ok(json!({{"calls": 0}})),
            Self::STATE_VERSION => Ok(state),
            _ => Err("unsupported state version".into()),
        }}
    }}

    fn call(ctx: &NativeContext, _service: &str, method: &str, args: &[Value]) -> Result<Value> {{
        match method {{
            "read" => {method},
            "measure" => {{
                let text = args.first().and_then(Value::as_str).ok_or("expected text")?;
                Self::record(ctx)?;
                Ok(json!(text.graphemes(true).count()))
            }}
            "calls" => Ok(ctx.state()?["calls"].clone()),
            "pid" => Ok(json!(std::process::id())),
            _ => Err("unknown method".into()),
        }}
    }}
{event}}}

export_native!(TextKit);
'''


# Author builds only. Unload in a separate process so Cargo can immediately
# replace the library. Install/verify never load the published code.
PROBE = """
import ctypes,sys
lib=ctypes.CDLL(sys.argv[1])
entry=lib.rutis_native_v1
describe=lib.rutis_native_manifest_v1
describe.restype=ctypes.c_char_p
sys.stdout.buffer.write(describe())
"""


def source_digest(directory, *, skip_lock=False):
    from .packages import digest, plain, tree
    files = {}
    for p in plain(directory).iterdir():
        if p.name in ("target", "bin", ".git", ".gitignore") or (skip_lock and p.name == "Cargo.lock"):
            continue
        for source in (tree(p) if plain(p).is_dir() else (p,)):
            files[source.relative_to(directory).as_posix()] = source.read_bytes()
    return digest(files)


def validate(name, info, binary, kind):
    from .packages import Error
    if info.get("platform") != target():
        raise Error(f"{name}: expected Rust target {target()}, got {info.get('platform')}")
    plugins = info.get("plugins")
    if kind=="rust-native":
        version=info.get("stateVersion")
        if (info.get("runtime")!="rutis-rust-native:1" or info.get("moduleApi")!=1
                or type(version) is not int or not 1<=version<=2147483647):
            raise Error(f"{name}: incompatible native Rust manifest")
    elif info.get("runtime")!="rutis-rust-runtime:1" or info.get("protocol")!=5:
        raise Error(f"{name}: incompatible Rust manifest")
    if (info.get("manifest") != 1 or info.get("pluginApi") != 3
            or not isinstance(plugins, dict) or set(plugins) != {name}
            or not isinstance(plugins[name], dict) or not isinstance(plugins[name].get("provides"), dict)
            or not re.fullmatch(r"[0-9a-f]{64}", str(info.get("cargoLockSha256","")))):
        raise Error(f"{name}: incompatible Rust manifest")
    if not binary or hashlib.sha256(binary).hexdigest() != info.get("binarySha256"):
        raise Error(f"{name}: Rust binary digest mismatch")


def artifacts(root, name, kind):
    from .packages import Error, decode, plain
    directory = plain(root/name)
    dest = plain(directory/"bin")
    try:
        files = {key: plain(dest/key).read_bytes() for key in (filename(kind), "manifest.json", "NOTICES.txt")}
        receipt = plain(dest/"source.sha256").read_text(encoding="ascii")
    except FileNotFoundError:
        raise Error(f"{name}: missing Rust artifact, run build")
    validate(name, decode(files["manifest.json"]), files[filename(kind)],kind)
    if source_digest(directory) != receipt:
        raise Error(f"{name}: Rust sources changed, run build")
    return {f"{name}/bin/{key}": data for key, data in files.items()}


def notices(artifacts):
    # Collect available notices of compiled dependencies without distributing
    # developer paths, local sources or the Cargo cache.
    lines = []
    for directory in sorted(artifacts, key=lambda p: p.name):
        meta = tomllib.loads((directory/"Cargo.toml").read_text(encoding="utf8"))["package"]
        lines.append(f"{meta['name']} {meta['version']} {meta.get('license', '')}")
        for path in sorted(directory.iterdir()):
            if path.is_file() and path.name.upper().startswith(("LICENSE", "COPYING", "NOTICE", "COPYRIGHT")):
                lines.append(path.read_text(encoding="utf8", errors="replace"))
    return "\n\n".join(lines).encode()


def build(project, selected, locked):
    from .packages import Error, decode, encode, plain
    from .project import commit
    names = [n for n, lang in project.meta["plugins"].items() if lang in KINDS]
    if selected:
        if selected not in names:
            raise Error(f"no local Rust plugin: {selected}")
        names = [selected]
    if not names:
        raise Error("no local Rust plugins to build")
    cargo = shutil.which(os.environ.get("CARGO", "cargo"))
    if not cargo:
        raise Error("Rust build requires Cargo on PATH or CARGO")
    for name in names:
        kind=project.meta["plugins"][name]
        native=kind=="rust-native"
        directory = plain(project.root/name)
        manifest = plain(directory/"Cargo.toml")
        crate = tomllib.loads(manifest.read_text(encoding="utf8"))["package"]["name"]
        unit = ["--lib"] if native else ["--bin",crate]
        cmd = [cargo, "build", "--release", *unit, "--manifest-path", str(manifest),
               "--target-dir", str(directory/"target"), "--message-format=json-render-diagnostics"]
        if locked:
            cmd.append("--locked")
        before = source_digest(directory, skip_lock=True)
        result = subprocess.run(cmd, cwd=directory, stdout=subprocess.PIPE)
        if result.returncode:
            raise Error(f"{name}: Cargo failed, previous binary retained")
        binary = None
        deps = set()
        for line in result.stdout.splitlines():
            obj = json.loads(line)
            if obj.get("reason") != "compiler-artifact":
                continue
            if Path(obj["manifest_path"]).resolve() != manifest.resolve():
                deps.add(Path(obj["manifest_path"]).parent)
            elif native and "cdylib" in obj["target"]["crate_types"]:
                binary=next((Path(f) for f in obj["filenames"] if Path(f).suffix==Path(LIBRARY).suffix),None)
            elif not native and obj.get("executable") and obj["target"]["name"]==crate:
                binary=Path(obj["executable"])
        if binary is None:
            raise Error(f"{name}: Cargo did not emit the expected artifact")
        probe=[sys.executable,"-I","-c",PROBE,binary] if native else [binary,"--rutis-manifest"]
        run = subprocess.run(probe,cwd=directory,stdout=subprocess.PIPE,timeout=15)
        if run.returncode:
            raise Error(f"{name}: Rust manifest failed")
        info = decode(run.stdout)
        data = binary.read_bytes()
        info["binarySha256"] = hashlib.sha256(data).hexdigest()
        info["cargoLockSha256"] = hashlib.sha256((directory/"Cargo.lock").read_bytes()).hexdigest()
        validate(name, info, data, kind)
        if before != source_digest(directory, skip_lock=True):
            raise Error(f"{name}: sources changed during compilation, run build again")
        # Commit the executable last. The host watches only this file.
        commit(directory, {"bin/NOTICES.txt":notices(deps), "bin/manifest.json":encode(info),
                           "bin/source.sha256":source_digest(directory).encode(), "bin/"+filename(kind):data})
        print(f"built {name} ({target()})")
