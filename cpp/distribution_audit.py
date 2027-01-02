"""Inspect linked images before assigning a Unix platform tag. No code from them is loaded."""
from hashlib import sha256
from pathlib import Path
import platform
import sys
import json
import tarfile
import re
import subprocess
import os

BASELINES = {"x86_64": (2, 17), "aarch64": (2, 28)}
GLIBC_LIBS = {"libc.so.6", "libm.so.6", "libdl.so.2", "libpthread.so.0", "librt.so.1",
              "libutil.so.1", "libresolv.so.2", "ld-linux-x86-64.so.2", "ld-linux-aarch64.so.1"}


def validate(profile, cpu, record):
    required = set(record["needed"])
    if not required or record["search_paths"]:
        raise ValueError("empty dependencies or unexpected library path")
    if profile == "macos":
        if cpu not in ("arm64", "x86_64") or any(not x.startswith(("/usr/lib/", "/System/Library/"))
                                                or ".." in Path(x).parts for x in required):
            raise ValueError(f"non-system macOS library {required}")
        return
    if cpu not in BASELINES:
        raise ValueError("unsupported architecture")
    if profile == "musl":
        if required != {f"libc.musl-{cpu}.so.1"} or record["versions"]:
            raise ValueError(f"unexpected musl dependencies {required}")
    elif profile == "gnu":
        if required - GLIBC_LIBS or "libc.so.6" not in required or not record["versions"]:
            raise ValueError(f"unexpected GNU dependencies {required}")
        for v in record["versions"]:
            if not re.fullmatch(r"GLIBC_\d+\.\d+(?:\.\d+)?", v) or tuple(
                    map(int, v[6:].split("."))) > BASELINES[cpu]:
                raise ValueError(f"{v} outside {cpu} baseline")
    else:
        raise ValueError(f"unknown profile {profile}")


def inspect(image, profile, cpu):
    def output(*args):
        return subprocess.check_output([*args, image], text=True, env={**os.environ, "LC_ALL":"C"})
    if profile == "macos":
        items = [l.strip().split(" (compatibility")[0] for l in output("otool","-L").splitlines()[1:]]
        if image.suffix == ".dylib":
            if items.pop(0) != output("otool","-D").splitlines()[1].strip():
                raise ValueError("missing dylib identity")
        paths = re.findall(r"cmd LC_RPATH",output("otool","-l"))
        versions = []
    else:
        dyn = output("readelf","-W","-d")
        items = re.findall(r"\(NEEDED\).*?\[(.*?)\]",dyn)
        paths = re.findall(r"\((?:RPATH|RUNPATH)\).*?\[(.*?)\]",dyn)
        versions = re.findall(r"\bName:\s+(\S+)", output("readelf","-W","-V").split("Version needs section")[-1])
    report = dict(sha256=sha256(image.read_bytes()).hexdigest(), needed=sorted(items),
                  versions=sorted(set(versions)),search_paths=paths)
    validate(profile,cpu,report)
    return report


def linux_tag(profile, cpu):
    if cpu not in BASELINES or profile not in ("gnu","musl"):
        raise ValueError("unknown Linux baseline")
    return (("manylinux_2_" + str(BASELINES[cpu][1])) if profile=="gnu" else "musllinux_1_2") + "_" + cpu


def inventory(sdk, profile):
    cpu = platform.machine().lower()
    ffi = "librutis_ffi." + ("dylib" if profile=="macos" else "so")
    return dict(profile=profile, cpu=cpu,
                images={p.name:inspect(p, profile, cpu) for p in (sdk/"bin/rutis-host",sdk/"lib"/ffi)})


if __name__ == "__main__":
    prefix, profile, directory, revision = sys.argv[1:]
    sdk, out = Path(prefix), Path(directory)
    proof = inventory(sdk,profile)
    proof["revision"] = revision
    out.mkdir(parents=True,exist_ok=True)
    files = ["lib/"+name for name in proof["images"] if name.startswith("librutis")]
    files += ["bin/rutis-ftlc","share/rutis/FTLC-LICENSE","share/rutis/FTLC-APACHE-2.0.txt"]
    files += ["include/rutis_ffi.h","share/rutis/manifest.json","share/rutis/LICENSE","share/rutis/OpenSSL-LICENSE"]
    if profile!="macos":
        files += ["share/rutis/COPYING.RUNTIME","share/rutis/COPYING3"]
    with tarfile.open(out/"embedding.tar.gz","w:gz") as tar:
        for rel in files:
            tar.add(sdk/rel, arcname=rel)
    proof["embedding"] = sha256((out/"embedding.tar.gz").read_bytes()).hexdigest()
    print(json.dumps(proof, indent=2))
    (out/"distribution.json").write_text(json.dumps(proof,indent=2)+"\n",encoding="utf8")
