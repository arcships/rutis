"""Rust author tools. Only build() invokes Cargo. Consumers need only artifact bytes."""
from pathlib import Path
import hashlib
import json
import os
import platform
import re
import shutil
import subprocess
import tempfile
import tomllib
import sys

HOME = Path(__file__).resolve().parents[2]
KINDS = ("rust", "rust-native")
LIBRARY = "plugin" + {"win32":".dll", "darwin":".dylib"}.get(sys.platform, ".so")
PROGRAM = "plugin.exe" if os.name == "nt" else "plugin"


def target():
    if os.name=="nt":
        # platform.uname() can fall back to starting cmd.exe /c ver when
        # WMI is busy. Match the consumer architecture without a subprocess.
        import sysconfig
        build=sysconfig.get_platform().lower()
        cpu={"win32":"x86","win-amd64":"x86_64","win-arm64":"aarch64"}.get(build,build)
        return "windows/"+cpu
    system = {"darwin":"macos"}.get(sys.platform,sys.platform)
    cpu = os.uname().machine.lower()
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
    for path in ("src/lib.rs", "src/native.rs", "src/wire.rs", "src/argument.rs", "src/timers.rs", "Cargo.toml", "LICENSE"):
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


def dynamic_std(kind):
    # dyld does not unload Mach-O images with thread-local descriptors.
    # Keep libstd separate so it can outlive each reloadable plugin.
    return sys.platform == "darwin" and kind == "rust-native"


def std_name(filename):
    return isinstance(filename, str) and re.fullmatch(r"libstd-[0-9a-f]+\.dylib", filename)


def std_artifact(directory, binary):
    from .packages import Error
    rustc = os.environ.get("RUSTC", "rustc")
    folder = subprocess.check_output([rustc, "--print", "target-libdir"], cwd=directory,
                                     text=True).strip()
    deps = subprocess.check_output(["otool", "-L", binary], text=True)
    libs = [p for p in Path(folder).glob("libstd-*.dylib")
            if std_name(p.name) and "@rpath/"+p.name in deps]
    if len(libs) != 1:
        raise Error("native Rust needs one matching @rpath/libstd dylib")
    return libs[0]


def validate(name, info, binary, kind, runtime=None):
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
    # SDK 1.0 manifests predate feature negotiation. Keep that sync-only
    # profile readable and reject any unsatisfied claim before activation.
    capabilities=info.get("capabilities",[])
    needs=info.get("requires",[])
    for values in (capabilities,needs):
        if (not isinstance(values,list) or any(not isinstance(v,str) or not v for v in values)
                or len(values)!=len(set(values))):
            raise Error(f"{name}: invalid Rust capability list")
    required=set(needs)
    for methods in plugins[name]["provides"].values():
        if not isinstance(methods,dict) or any(v not in ("sync","async") for v in methods.values()):
            raise Error(f"{name}: invalid Rust method declaration")
        if "async" in methods.values():
            required.add("async")
    if kind=="rust-native":
        # A forged advertisement cannot change the C++ module ABI.
        native={"dependencies","optional","sync","events","waterfall","cancellation","state-migration"}
        missing=required-native
        if missing:
            feature=sorted(missing)[0]
            raise Error(f"{name}: {feature}: unsupported by native Rust ABI 1, publish as a Rust process plugin")
    missing=required-set(capabilities)
    if missing:
        raise Error(f"{name}: missing Rust capability {sorted(missing)[0]}")
    if not binary or hashlib.sha256(binary).hexdigest() != info.get("binarySha256"):
        raise Error(f"{name}: Rust binary digest mismatch")
    if dynamic_std(kind):
        lib = info.get("rustStd")
        if not std_name(lib) or not runtime or set(runtime) != {lib}:
            raise Error(f"{name}: missing or unexpected Rust standard library")
        if hashlib.sha256(runtime[lib]).hexdigest() != info.get("rustStdSha256"):
            raise Error(f"{name}: Rust standard library digest mismatch")
        # rustc produces a thin little-endian Mach-O 64-bit image. A crate
        # defining its own TLS still cannot use the unloadable profile.
        if len(binary)<32 or binary[:4]!=bytes.fromhex("cffaedfe"):
            raise Error(f"{name}: expected a 64-bit Mach-O plugin")
        if int.from_bytes(binary[24:28], "little") & 0x800000:  # MH_HAS_TLV_DESCRIPTORS
            raise Error(f"{name}: native Rust plugin contains thread-local storage, use rust: instead")
    elif runtime or "rustStd" in info or "rustStdSha256" in info:
        raise Error(f"{name}: unexpected Rust standard library")


def artifacts(root, name, kind):
    from .packages import Error, decode, plain
    directory = plain(root/name)
    dest = plain(directory/"bin")
    try:
        files = {key: plain(dest/key).read_bytes() for key in (filename(kind), "manifest.json", "NOTICES.txt")}
        receipt = plain(dest/"source.sha256").read_text(encoding="ascii")
    except FileNotFoundError:
        raise Error(f"{name}: missing Rust artifact, run build")
    info = decode(files["manifest.json"])
    runtime = {}
    lib = info.get("rustStd")
    if dynamic_std(kind) and std_name(lib) and plain(dest/lib).is_file():
        runtime[lib] = (dest/lib).read_bytes()
    validate(name, info, files[filename(kind)], kind, runtime)
    files.update(runtime)
    if source_digest(directory) != receipt:
        raise Error(f"{name}: Rust sources changed, run build")
    return {f"{name}/bin/{key}": data for key, data in files.items()}


def std_notices(directory):
    rustc = os.environ.get("RUSTC", "rustc")
    sysroot = subprocess.check_output([rustc, "--print", "sysroot"], cwd=directory, text=True)
    doc = Path(sysroot.strip())/"share/doc/rust"
    paths = [doc/"COPYRIGHT-library.html", *sorted((doc/"licenses").glob("*.txt"))]
    if not paths[0].exists():
        paths[0] = doc/"COPYRIGHT.html"
    return b"\n\n".join([b"Rust standard library", *(p.read_bytes() for p in paths if p.is_file())])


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
        if dynamic_std(kind):
            cmd[1] = "rustc"
            # Only the final cdylib needs dynamic std. The host adds a private
            # link named runtime beside the staged image, pointing to its bin.
            cmd += ["--", "-Cprefer-dynamic", "-Clink-arg=-Wl,-rpath,@loader_path/runtime"]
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
        runtime = {}
        with tempfile.TemporaryDirectory(prefix="rutis manifest ") as tmp:
            probe_binary = binary
            if dynamic_std(kind):
                lib = std_artifact(directory, binary)
                runtime[lib.name] = lib.read_bytes()
                probe_binary = Path(tmp)/LIBRARY
                shutil.copyfile(binary, probe_binary)
                (Path(tmp)/"runtime").mkdir()
                (Path(tmp)/"runtime"/lib.name).write_bytes(runtime[lib.name])
            probe = [sys.executable,"-I","-c",PROBE,probe_binary] if native else [binary,"--rutis-manifest"]
            run = subprocess.run(probe,cwd=directory,stdout=subprocess.PIPE,timeout=15)
        if run.returncode:
            raise Error(f"{name}: Rust manifest failed")
        info = decode(run.stdout)
        data = binary.read_bytes()
        info["binarySha256"] = hashlib.sha256(data).hexdigest()
        info["cargoLockSha256"] = hashlib.sha256((directory/"Cargo.lock").read_bytes()).hexdigest()
        if runtime:
            info["rustStd"] = lib.name
            info["rustStdSha256"] = hashlib.sha256(runtime[lib.name]).hexdigest()
        validate(name, info, data, kind, runtime)
        if before != source_digest(directory, skip_lock=True):
            raise Error(f"{name}: sources changed during compilation, run build again")
        # Commit the executable last. The host watches only this file.
        extra = {"bin/"+key: value for key, value in runtime.items()}
        credits = notices(deps)
        if runtime:
            credits += b"\n\n" + std_notices(directory)
        commit(directory, {**extra, "bin/NOTICES.txt":credits, "bin/manifest.json":encode(info),
                           "bin/source.sha256":source_digest(directory).encode(), "bin/"+filename(kind):data})
        print(f"built {name} ({target()})")
