"""Build local-only preview packages from a clean CMake Runtime installation."""
import argparse
from base64 import urlsafe_b64encode
import gzip
import distribution_audit
from hashlib import sha256
from io import BytesIO
import json
from pathlib import Path
import platform
import re
import subprocess
import sys
import tarfile
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[1]
WINDOWS = sys.platform == "win32"
EXE = "rutis-host.exe" if WINDOWS else "rutis-host"

WORKER = EXE.replace("-host","-ftlc")
FTLC = json.loads((ROOT/"cpp/ftlc/release.json").read_bytes())["version"]


def target(image, profile=None):
    # A native Python and a native build are required. Do not mislabel cross
    # builds or promise compatibility with an untested Linux libc baseline.
    arch = platform.machine().lower()
    arch = {"amd64":"x86_64", "arm64":"aarch64"}.get(arch, arch)
    if WINDOWS:
        pos = int.from_bytes(image[60:64], "little")
        if arch == "x86_64" and image[pos:pos+6] == b"PE\0\0\x64\x86":
            return "win32-x64", "win_amd64"
    if sys.platform == "linux" and image[:6] == b"\x7fELF\x02\x01":
        if arch == {62:"x86_64",183:"aarch64"}.get(int.from_bytes(image[18:20],"little")):
            if profile:
                return ("linux-x64" if arch=="x86_64" else "linux-arm64") + ("-musl" if profile=="musl" else ""), distribution_audit.linux_tag(profile,arch)
            return ("linux-x64" if arch == "x86_64" else "linux-arm64"), "linux_" + arch
    if sys.platform == "darwin" and image[:4] == b"\xcf\xfa\xed\xfe":
        if arch == {7:"x86_64",12:"aarch64"}.get(image[4]):
            host = platform.mac_ver()[0].split(".")[0]
            arm = arch == "aarch64"
            return ("darwin-arm64" if arm else "darwin-x64"), f"macosx_{host}_0_" + ("arm64" if arm else arch)
    raise ValueError("requires a matching native 64-bit build")


def inputs(stage):
    binaries, notices = {}, {}
    for path in sorted(stage.rglob("*")):
        rel = path.relative_to(stage).as_posix()
        if path.is_symlink() or (WINDOWS and path.is_junction()):
            raise ValueError("unexpected link: " + rel)
        if path.is_dir():
            continue
        if rel in ("bin/"+EXE, "bin/"+WORKER) or (WINDOWS and re.fullmatch(
                r"bin/(?:lib(?:ssl|crypto|eay)|ssleay)[\w.-]*\.dll", rel, re.I)):
            binaries[path.name] = path.read_bytes()
        elif rel in ("share/rutis/LICENSE", "share/rutis/OpenSSL-LICENSE",
                     "share/rutis/FTLC-LICENSE", "share/rutis/FTLC-APACHE-2.0.txt",
                     "share/rutis/COPYING.RUNTIME", "share/rutis/COPYING3"):
            notices[path.name] = path.read_bytes()
        else:
            raise ValueError("use a fresh --component Runtime prefix, unexpected " + rel)
    if not binaries.get(EXE) or not notices.get("LICENSE"):
        raise ValueError("incomplete Runtime installation")
    if any(b.lower().endswith(".dll") for b in binaries) and not notices.get("OpenSSL-LICENSE"):
        raise ValueError("set RUTIS_OPENSSL_LICENSE before staging DLLs")
    if WORKER in binaries and not all(notices.get(key) for key in ("FTLC-LICENSE","FTLC-APACHE-2.0.txt")):
        raise ValueError("missing FTLC license")
    return binaries, notices


def zipped(name, files):
    with zipfile.ZipFile(name, "w", zipfile.ZIP_DEFLATED) as archive:
        for path,data in sorted(files.items()):
            entry = zipfile.ZipInfo(path)
            entry.create_system = 3
            entry.external_attr = (0o100755 if path.endswith((EXE,WORKER)) else 0o100644) << 16
            archive.writestr(entry, data, compress_type=zipfile.ZIP_DEFLATED)


def tarred(name, files):
    with name.open("wb") as stream, gzip.GzipFile(filename="",fileobj=stream,mode="wb",mtime=0) as gz, \
            tarfile.open(fileobj=gz,mode="w") as archive:
        for path,data in sorted(files.items()):
            entry = tarfile.TarInfo(path)
            entry.mode = 0o755 if path.endswith(("rutis-host","rutis-ftlc",EXE,WORKER,".mjs")) else 0o644
            entry.size = len(data)
            archive.addfile(entry, BytesIO(data))


def wheel(out, version, tag, binaries, notices, rc=None):
    sdk_version = version
    version += ".dev0+cpp" if rc is None else f"rc{rc}+cpp"
    stem = "rutis_host-" + version
    meta = stem + ".dist-info/"
    name = out / f"{stem}-py3-none-{tag}.whl"
    files = {f"{stem}.data/scripts/{k}":v for k,v in binaries.items()}
    files.update({meta + k:v for k,v in notices.items()})
    files[meta + "METADATA"] = (
        f"Metadata-Version: 2.1\nName: rutis-host\nVersion: {version}\n"
        "Summary: Local C++ candidate\nLicense: MIT\nRequires-Python: >=3.12\n"
        f"Requires-Dist: rutis=={sdk_version}\n\n").encode()
    files[meta + "WHEEL"] = (
        "Wheel-Version: 1.0\nGenerator: rutis-local\nRoot-Is-Purelib: false\n"
        f"Tag: py3-none-{tag}\n").encode()
    record = []
    for path,data in sorted(files.items()):
        digest = urlsafe_b64encode(sha256(data).digest()).decode().rstrip("=")
        record.append(f"{path},sha256={digest},{len(data)}\n")
    files[meta+"RECORD"] = ("".join(record)+meta+"RECORD,,\n").encode()
    zipped(name, files)
    return name


def node_packages(out, version, platform_id, binaries, notices, rc=None):
    sources = ROOT/"node/rutis-host"
    version += "-cpp.0" if rc is None else f"-rc.{rc}"
    os_name,cpu,*abi = platform_id.split("-")
    module = "@arcships/rutis-host-" + platform_id
    binary = out / f"rutis-host-{platform_id}-{version}.tgz"
    cli = out / f"rutis-host-{version}.tgz"
    def manifest(name, **extra):
        return json.dumps(dict(name=name,version=version,license="MIT",private=True,**extra),
                          sort_keys=True).encode() + b"\n"
    files = {"package/bin/"+k:v for k,v in binaries.items()}
    files.update({"package/"+k:v for k,v in notices.items()})
    libc = {}
    if os_name=="linux" and "COPYING.RUNTIME" in notices:
        libc = {"libc":["musl" if abi else "glibc"]}
    files["package/package.json"] = manifest(module,os=[os_name],cpu=[cpu],**libc)
    if not WINDOWS:
        forwarder = out/"npm-signal-group.node"
        subprocess.run(["sh",sources/"scripts/build-signal-group.sh",forwarder],check=True,timeout=90)
        files["package/bin/npm-signal-group.node"] = forwarder.read_bytes()
    tarred(binary, files)
    # Use the same JS entry point as the release train. The application
    # supplies its locked Node runner separately in this offline preview.
    launcher = (sources/"bin/rutis-host.mjs").read_bytes()
    if abi:
        key = b"@arcships/rutis-host-${platform}"
        if launcher.count(key)!=2:
            raise ValueError("check musl launcher against current Node entry point")
        launcher = launcher.replace(key, key+b"-musl")
    tarred(cli, {
        "package/LICENSE":notices["LICENSE"],
        "package/bin/rutis-host.mjs":launcher,
        "package/package.json":manifest("@arcships/rutis-host",bin={"rutis-host":"bin/rutis-host.mjs"},
                                         dependencies={module:version},engines={"node":">=22"}),
    })
    return binary,cli


def package(stage, out, profile=None, *, rc=None, expected_host=None):
    if rc is not None and (type(rc) is not int or rc <= 0 or expected_host is None):
        raise ValueError("RC rehearsal requires a positive sequence and a previously tested host")
    stage = stage.resolve(strict=True)
    out = out.resolve()
    if out == stage or stage in out.parents:
        raise ValueError("use a separate package destination")
    binaries, notices = inputs(stage)
    if expected_host is not None and sha256(binaries[EXE]).hexdigest()!=expected_host:
        raise ValueError("distribution does not match the tested host")
    if profile:
        if sys.platform!="linux" or not {"OpenSSL-LICENSE","COPYING3","COPYING.RUNTIME"} <= notices.keys():
            raise ValueError("Linux distribution requires static OpenSSL and GCC notices")
        distribution_audit.inspect(stage/"bin"/EXE,profile,platform.machine().lower())
    system,tag = target(binaries[EXE], profile)
    if not binaries.get(WORKER):
        raise ValueError("candidate requires the bundled rutis-ftlc compiler")
    target(binaries[WORKER], profile)
    version_line = subprocess.check_output([stage/"bin"/WORKER,"--version"],text=True,timeout=15)
    if not version_line.startswith("ftlc "+FTLC+" "):
        raise ValueError("wrong FTLC version")
    version = json.loads((ROOT/"node/rutis-host/package.json").read_bytes())["version"]
    line = subprocess.check_output([stage/"bin"/EXE,"--version"],text=True,timeout=15)
    if line.strip() != f"rutis-host {version}-experimental (C++, protocol 5)":
        raise ValueError("mismatched host and launcher")
    out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=out) as work:
        tmp = Path(work)
        flavor = "-cpp-" if rc is None else f"-rc.{rc}-"
        plain = tmp / ("rutis-host-" + version + flavor + system + (".zip" if WINDOWS else ".tar.gz"))
        files = {"bin/"+k:v for k,v in binaries.items()}
        files.update({"share/rutis/"+k:v for k,v in notices.items()})
        (zipped if WINDOWS else tarred)(plain, files)
        packages = [plain, wheel(tmp, version, tag, binaries, notices, rc),
                    *node_packages(tmp, version, system, binaries, notices, rc)]
        result = dict(target=system, host=sha256(binaries[EXE]).hexdigest(), files={
            item.name:sha256(item.read_bytes()).hexdigest() for item in packages})
        result["compiler"] = dict(version=FTLC, sha256=sha256(binaries[WORKER]).hexdigest())
        for item in packages:
            item.replace(out/item.name)
        manifest = tmp/"runtime.json"
        manifest.write_bytes((json.dumps(result,indent=2)+"\n").encode())
        manifest.replace(out/manifest.name)
        return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stage", type=Path, help="trusted prefix from cmake --install --component Runtime")
    parser.add_argument("out", type=Path)
    parser.add_argument("--linux-abi", choices=("gnu","musl"))
    args = parser.parse_args()
    print(json.dumps(package(args.stage,args.out,args.linux_abi),indent=2))
