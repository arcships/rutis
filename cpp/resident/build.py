"""Build the opt-in development host with a private, patched copy of FTLC 0.4.27."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import build_ftlc
from ftlc_inputs import PATCH, private_build, tree_digest

DEFAULT = build_ftlc.DEFAULT / "resident"
SOURCE = Path(os.environ.get("FTLC_SOURCE", build_ftlc.DEFAULT / "toolchain/upstream"))
FLAGS = ["-std=c++23", "-O3", "-DFTL_ARCH_X64", "-DFTL_OS_WINDOWS", "-Isrc", "-Ibuild"]


def prepare(cc, source, out):
    if not (source/"src/unity.cpp").is_file():
        raise SystemExit("Provide --source pointing at a clean FTLC 0.4.27 source tree")
    with private_build(cc, source, out):
        return _prepare(cc, source, out)


def _prepare(cc, source, out):
    digest = hashlib.sha256(b"stage-v2" + PATCH.read_bytes())
    digest.update(Path(cc).read_bytes())
    for path in sorted((source/"src").rglob("*")):
        if path.is_file():
            digest.update(path.relative_to(source).as_posix().encode())
            digest.update(path.read_bytes())
    stage = out/("embedded-"+digest.hexdigest()[:16])
    def signature(root):
        return tree_digest(root, [p for name in ("src", "build") for p in (root/name).rglob("*")])

    if stage.exists():
        stamp = stage/"prepared.sha256"
        if not stamp.is_file() or stamp.read_text() != signature(stage):
            raise SystemExit(f"Invalid FTLC stage, use a fresh output directory: {stage}")
        return stage

    with tempfile.TemporaryDirectory(dir=out) as tmp:
        work = Path(tmp)/"ftlc"
        shutil.copytree(source/"src", work/"src")
        shutil.copy2(source/"LICENSE", work)
        (work/"build").mkdir()

        def run(*cmd):
            subprocess.run(cmd, cwd=work, check=True, timeout=180)

        # Git must resolve src/ against the private copy, even inside Rutis.
        run("git", "init", "-q")
        run("git", "-c", "core.autocrlf=false", "apply", PATCH)
        run(cc, "-std=c++23", "-O3", "src/tools/mkembed.cpp", "-o", "build/mkembed.exe")
        run(work/"build/mkembed.exe", "src", "build", "x64-windows")
        run(cc, *FLAGS, "src/tools/mkimage.cpp", "-o", "build/mkimage.exe")
        run(work/"build/mkimage.exe", "build/libimage.bin", "build/libimage_embed.cpp")
        (work/"prepared.sha256").write_text(signature(work), encoding="ascii")
        work.rename(stage)
    return stage


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--compiler", default=os.environ.get("FTLC"))
    cli.add_argument("--source", type=Path, default=SOURCE)
    cli.add_argument("--out-dir", type=Path, default=DEFAULT)
    cli.add_argument("--prepare-only", action="store_true")
    cli.add_argument("--measure", type=Path, help="save Windows build timing and peak memory")
    args = cli.parse_args()
    cc = build_ftlc.compiler(args.compiler)
    out = args.out_dir.resolve()
    out.mkdir(parents=True, exist_ok=True)
    start = time.perf_counter_ns()
    stage = prepare(cc, args.source.resolve(), out)
    if args.prepare_only:
        print(stage)
        return
    exe = out/"rutis-host-ftlc.exe"
    cmd = build_ftlc.command(cc, HERE.parent, exe, opt="-O3")
    cmd[1:1] = [*FLAGS[2:], "-I"+HERE.as_posix(), "-DRUTIS_RESIDENT", "-static",
                (HERE/"compiler.cpp").as_posix(), (HERE/"watch.cpp").as_posix()]
    if args.measure:
        sys.path.insert(0, str(HERE.parent/"bench"))
        from ftlc_build import measure
        stats = measure(cmd, cwd=stage)
        report = dict(host_build=stats, prepare_and_build_ms=(time.perf_counter_ns()-start)/1e6)
        args.measure.parent.mkdir(parents=True, exist_ok=True)
        args.measure.write_text(json.dumps(report, indent=2), encoding="utf-8")
    else:
        subprocess.run(cmd, cwd=stage, check=True, timeout=240)
    print(exe)


if __name__ == "__main__":
    main()
