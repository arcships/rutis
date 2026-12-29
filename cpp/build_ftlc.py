"""Compile the complete Rutis host from source with FTLC, without a linker driver."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
SUFFIX = ".exe" if os.name == "nt" else ""
DEFAULT = REPO / "target/ftlc"
# Keep Windows commit bounded on machines with many logical processors.
JOBS = 4


def compiler(path=None):
    if path:
        return str(Path(path).resolve())
    bundled = DEFAULT / "toolchain" / ("ftlc" + SUFFIX)
    if bundled.is_file():
        return str(bundled)
    exe = shutil.which("ftlc")
    if not exe:
        raise SystemExit("FTLC not found. Supply --compiler path/to/ftlc or set FTLC.")
    return exe


def command(cc, source, output, entry="src/main.cpp", opt="-O0", jobs=JOBS):
    # FTLC compiles and links all input files in one process.
    files = sorted(p for p in (source / "src").glob("*.cpp") if p.name != "main.cpp")
    args = [cc, "--cache=off", "-std=c++23", opt, "-I" + (source / "include").as_posix()]
    if jobs:
        args.append(f"-j{jobs}")
    return args + [p.as_posix() for p in files] + [(source / entry).as_posix(), "-o", output.as_posix()]


def enable_modules(cmd, out, cc):
    # The same source patch and SDK are used in the installed executable.
    from resident.build import prepare, SOURCE, DEFAULT as STAGE
    STAGE.mkdir(parents=True,exist_ok=True)
    stage=prepare(cc,SOURCE.resolve(),STAGE)
    sdk=(HERE/"include/rutis/module.hpp").read_text(encoding="utf8")
    (out/"rutis_module_sdk.inc").write_text('static constexpr char module_sdk[]=R"sdk('+sdk+')sdk";\n',encoding="utf8")
    cmd[1:1]=["-DRUTIS_CPP_ENGINE","-DFTL_ARCH_X64","-DFTL_OS_WINDOWS","-static",
              "-I"+out.as_posix(),"-I"+(stage/"src").as_posix(),"-I"+(stage/"build").as_posix(),
              "-I"+(HERE/"resident").as_posix(),(HERE/"resident/compiler.cpp").as_posix()]
    return stage


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", default=os.environ.get("FTLC"))
    parser.add_argument("--out-dir", type=Path, help="default: target/ftlc/bin or target/ftlc/release")
    parser.add_argument("--release", action="store_true", help="enable -O3")
    parser.add_argument("--test", action="store_true", help="build and run the test executables")
    parser.add_argument("-j", type=int, default=JOBS, help="compiler threads (0 uses FTLC default)")
    parser.add_argument("--without-modules",action="store_true",help="build with only prelinked and process plugins")
    args = parser.parse_args()
    cc = compiler(args.compiler)
    out = (args.out_dir or DEFAULT / ("release" if args.release else "bin")).resolve()
    out.mkdir(parents=True, exist_ok=True)

    def build(name, entry):
        exe = out / (name + SUFFIX)
        cmd=command(cc, HERE, exe, entry, "-O3" if args.release else "-O0", args.j)
        if name=="rutis-host" and not args.without_modules:
            enable_modules(cmd,out,cc)
        subprocess.run(cmd, check=True)
        return exe

    host = build("rutis-host", "src/main.cpp")
    if not args.test:
        return
    if not __debug__:
        raise SystemExit("Run tests with Python assertions enabled.")
    env = dict(os.environ, PYTHONDONTWRITEBYTECODE="1", RUTIS_PYTHON_PATH=str(REPO / "python/rutis"))

    # Network tests exercise the same OpenSSL imports as the shipped host.
    if os.name == "nt" and "RUTIS_OPENSSL_DIR" not in env:
        location = Path("C:/msys64/ucrt64/bin")
        if (location / "openssl.exe").is_file():
            env["RUTIS_OPENSSL_DIR"] = str(location)
            env["PATH"] = env.get("PATH", "") + os.pathsep + str(location)

    def run(name, *cmd):
        subprocess.run(cmd, env=env, check=True, timeout=150)
        print("PASS", name, flush=True)

    run("extensions",build("rutis-extensions","examples/extension/main.cpp"),HERE/"examples/extension/rutis.json")
    run("value", build("rutis-value", "tests/value.cpp"))
    cases = REPO / "specs/config-schema/cases.json"
    run("core", build("rutis-tests", "tests/core.cpp"), *([cases] if cases.is_file() else []))
    run("architecture", build("rutis-architecture", "tests/architecture.cpp"))
    run("promises", build("rutis-promises", "tests/promises.cpp"))
    run("native-async", build("rutis-async", "tests/async.cpp"), HERE / "tests/native-async.json")
    example = build("rutis-example", "examples/native/main.cpp")
    run("native", example)
    if not (REPO / "python/rutis/rutis").is_dir() or sys.version_info < (3, 12):
        print("SKIP integration tests (need Python 3.12+ and the Rutis Python SDK)")
        return
    run("embedding", example, HERE / "examples/native/rutis.json")
    versions = build("rutis-versions", "tests/versions.cpp")
    with tempfile.TemporaryDirectory(prefix="rutis versions ") as tmp:
        run("versions", versions, tmp, sys.executable)
    instances = build("rutis-instances", "tests/instances.cpp")
    with tempfile.TemporaryDirectory(prefix="rutis instances ") as tmp:
        run("instances", instances, tmp, sys.executable, REPO / "tests/fixtures/persisted")
    if not args.without_modules:
        run("source-modules",sys.executable,"-B",HERE/"tests/modules.py",host)
        run("module-sdk",sys.executable,"-B",HERE/"tests/sdk.py",host)
        run("packages",sys.executable,"-B",HERE/"tests/packages.py")
        run("plugin-workflow",sys.executable,"-B",HERE/"tests/workflow.py",host)
        run("package-upgrade",sys.executable,"-B",HERE/"tests/upgrade.py",host)
    run("remote", sys.executable, "-B", HERE / "tests/remote.py", host)
    run("framework", sys.executable, "-B", HERE / "tests/framework.py", host)
    for name, mode, enabled in [
        ("python-host", "py", True), ("dev-watch", "watch", True),
        ("multilang", "node", shutil.which("node") and (REPO / "node/rutis-runtime/node_modules/tsx").is_dir()),
        ("go-host", "go", shutil.which("go") and (REPO / "go/rutis/go.mod").exists()),
    ]:
        if enabled:
            run(name, sys.executable, "-B", HERE / "tests/host.py", host, mode)
        else:
            print("SKIP", name, "(runtime or SDK unavailable)")


if __name__ == "__main__":
    main()
