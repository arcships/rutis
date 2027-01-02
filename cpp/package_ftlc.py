"""Assemble and smoke-test a portable, local Windows x64 FTLC host distribution."""
import argparse
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from zipfile import ZipFile, ZipInfo, ZIP_DEFLATED

from build_ftlc import HERE, DEFAULT, REPO


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", type=Path, default=DEFAULT/"release/rutis-host.exe")
    parser.add_argument("--out", type=Path, default=REPO/"target/rutis-cpp-modules-win64.zip")
    parser.add_argument("--rust-demo-out",type=Path,help="build Rust demo packages and verify consumer deployment")
    parser.add_argument("--native-demo-out",type=Path,help="test Rust cdylib migration and export native Rust demo packages")
    parser.add_argument("--demo-out",type=Path,help="exercise the installed toolkit and retain the demo archives")
    parser.add_argument("--openssl",type=Path,default=Path(os.environ.get("RUTIS_OPENSSL_DIR","C:/msys64/ucrt64/bin")))
    opts=parser.parse_args()
    opts.out.parent.mkdir(parents=True,exist_ok=True)
    compiler=Path(os.environ.get("FTLC_SOURCE",DEFAULT/"toolchain/upstream"))
    with tempfile.TemporaryDirectory(dir=opts.out.parent) as tmp:
        root=Path(tmp)/"rutis"
        binary=root/"bin"
        binary.mkdir(parents=True)
        shutil.copy2(opts.host,binary/"rutis-host.exe")
        shutil.copy2(REPO/"LICENSE",root)
        shutil.copy2(compiler/"LICENSE",root/"FTLC-LICENSE")
        notice = compiler/"docs/apache-2.0.txt"
        if not notice.is_file():
            notice = compiler.parent/"docs/apache-2.0.txt"
        (root/"docs").mkdir()
        shutil.copy2(notice, root/"docs/apache-2.0.txt")
        for version in (4,3):
            pair=[opts.openssl/f"lib{name}-{version}-x64.dll" for name in ("ssl","crypto")]
            if all(path.is_file() for path in pair):
                for dll in pair:
                    shutil.copy2(dll,binary)
                shutil.copy2(opts.openssl.parent/"share/licenses/openssl/LICENSE",root/"OPENSSL-LICENSE")
                break
        else:
            raise SystemExit("Set --openssl to the MSYS2 bin directory for OpenSSL 3 or 4")
        (root/"include/rutis").mkdir(parents=True)
        shutil.copy2(HERE/"include/rutis/module.hpp",root/"include/rutis")
        shutil.copytree(REPO/"python/rutis/rutis",root/"python/rutis",ignore=shutil.ignore_patterns("__pycache__","*.pyc"))
        shutil.copytree(HERE/"rust-sdk",root/"rust-sdk",ignore=shutil.ignore_patterns("target"))
        sdk=root/"share/rutis/sdk"
        sdk.mkdir(parents=True)
        shutil.copy2(REPO/"Package.swift",sdk)
        for directory in ("node/rutis","node/rutis-runtime","bun/rutis-bun","go/rutis","swift/rutis"):
            for file in sorted((REPO/directory).rglob("*")):
                rel=file.relative_to(REPO/directory)
                if set(rel.parts)&{"node_modules","target",".build",".swiftpm",".git","__pycache__"}: continue
                if directory.startswith("go/"):
                    if set(rel.parts)&{"host","fixtures"} or file.name.endswith("_test.go"): continue
                    if file.suffix!=".go" and file.name not in ("go.mod","go.sum","LICENSE"): continue
                elif directory.startswith("swift/"):
                    if file.suffix not in (".swift",".h",".c",".modulemap",".json") and file.name!="LICENSE": continue
                elif rel.parts[0]!="src" and rel.as_posix() not in ("package.json","package-lock.json","LICENSE"): continue
                if file.is_file():
                    dest=sdk/directory/rel
                    dest.parent.mkdir(parents=True,exist_ok=True)
                    shutil.copy2(file,dest)
        shutil.copytree(HERE/"examples/contracts",root/"examples/contracts")
        shutil.copy2(HERE/"rutis.ps1",root)
        shutil.copytree(HERE/"tools",root/"tools",ignore=shutil.ignore_patterns("__pycache__","*.pyc"))
        shutil.copytree(HERE/"examples/modules",root/"example",ignore=shutil.ignore_patterns("__pycache__","release"))
        for suffix in (".md",".en.md"):
            shutil.copy2(HERE/("modules"+suffix),root/("README"+suffix))
            shutil.copy2(HERE/("packages"+suffix),root/("packages"+suffix))
            shutil.copy2(HERE/("rust"+suffix),root/("rust"+suffix))
        (root/"run.ps1").write_text(
            '$env:RUTIS_PYTHON_PATH = Join-Path $PSScriptRoot "python"\n'
            '$env:RUTIS_OPENSSL_DIR = Join-Path $PSScriptRoot "bin"\n'
            '& "$PSScriptRoot/tools/native.ps1" "$PSScriptRoot/bin/rutis-host.exe" @args\nexit $LASTEXITCODE\n',encoding="utf8")
        bundle=Path(tmp)/"dist.zip"
        with ZipFile(bundle,"w",compression=ZIP_DEFLATED) as archive:
            for file in sorted(root.rglob("*")):
                if file.is_file():
                    # Keep checkout times, local permissions and time zone out of the SDK.
                    entry = ZipInfo(file.relative_to(root).as_posix())
                    entry.create_system = 0
                    entry.external_attr = 0x20
                    data = file.read_bytes()
                    if file.name == "LICENSE" or file.suffix in {
                        ".cpp", ".hpp", ".json", ".lock", ".md", ".ps1", ".py", ".rs", ".toml",
                        ".go", ".mod", ".sum", ".mjs", ".ts", ".swift", ".h", ".c", ".modulemap"
                    }:
                        data = data.replace(b"\r\n", b"\n")
                    archive.writestr(entry, data, compress_type=ZIP_DEFLATED)
        target=Path(tmp)/"installed package"
        with ZipFile(bundle) as archive:
            archive.extractall(target)
        env=dict(os.environ, RUTIS_PYTHON_PATH=str(target.resolve()/"python"), PYTHONDONTWRITEBYTECODE="1")
        for key in ("FTLC","FTLC_SOURCE","PYTHONPATH","RUTIS_OPENSSL_DIR"):
            env.pop(key,None)
        command=[(target/"bin/rutis-host.exe").resolve(),"invoke","welcome.read","[]","example/rutis.json"]
        result=subprocess.run(command,cwd=target,env=env,check=True,timeout=45,text=True,stdout=subprocess.PIPE)
        if result.stdout.strip()!="1":
            raise RuntimeError("packaged three-plugin invocation failed")
        if opts.demo_out:
            subprocess.run([sys.executable,"-B",HERE/"tests/workflow.py","-",
                            target.resolve()/"tools/rutis.py",opts.demo_out.resolve()],
                           env=env,check=True,timeout=240)
        if opts.rust_demo_out:
            subprocess.run([sys.executable,"-B",HERE/"tests/rust_workflow.py","-",
                            "--tool",target.resolve()/"tools/rutis.py","--out",opts.rust_demo_out.resolve()],
                           env=env,check=True,timeout=300)
        if opts.native_demo_out:
            subprocess.run([sys.executable,"-B",HERE/"tests/rust_native_workflow.py","-",
                            "--tool",target.resolve()/"tools/rutis.py","--out",opts.native_demo_out.resolve()],
                           env=env,check=True,timeout=300)
        bundle.replace(opts.out)
    digest=hashlib.sha256(opts.out.read_bytes()).hexdigest()
    opts.out.with_suffix(".zip.sha256").write_text(digest+"  "+opts.out.name+"\n",encoding="ascii")
    print("PASS packaged host and three-plugin example",opts.out,digest)


if __name__=="__main__":
    main()
