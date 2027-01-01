"""Clean build, regressions and SDK for Windows x64. Requires Python 3.12+ and Git."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.request
from zipfile import ZipFile

from ftlc_inputs import HERE, LOCK, check, digest, tree_digest, verify

ROOT = HERE.parent
OUT = ROOT / "target/ftlc-repro"
SDK = "rutis-cpp-modules-win64.zip"
OPENSSL_FILES = ("bin/openssl.exe", "bin/libssl-4-x64.dll", "bin/libcrypto-4-x64.dll",
                 "etc/ssl/openssl.cnf", "share/licenses/openssl/LICENSE")


def fetch(cache, name, offline):
    item = LOCK["downloads"][name]
    path = cache / (name + "-" + item["sha256"])
    if path.exists():
        check(digest(path), item["sha256"], path)
        return path
    if offline:
        raise SystemExit(f"Missing offline input: {path}")
    print("Fetching", name, flush=True)
    with tempfile.TemporaryDirectory(dir=cache) as tmp:
        part = Path(tmp) / "download"
        for attempt in range(3):
            try:
                with urllib.request.urlopen(item["url"], timeout=90) as src, part.open("wb") as f:
                    shutil.copyfileobj(src, f)
                break
            except OSError:
                if attempt == 2:
                    raise
                time.sleep(attempt + 1)
        check(digest(part), item["sha256"], name)
        part.replace(path)
    return path


def inputs(work, cache, offline):
    cache.mkdir(exist_ok=True, parents=True)
    with ThreadPoolExecutor(4) as pool:
        files = dict(zip(LOCK["downloads"], pool.map(
            lambda name: fetch(cache, name, offline), LOCK["downloads"])))
    tool = work / "target/ftlc/toolchain"
    tool.mkdir(parents=True)
    cc = tool / "ftlc.exe"
    shutil.copyfile(files["ftlc"], cc)
    source = tool / "upstream"
    prefix = "ftlc-" + LOCK["commit"] + "/"
    with ZipFile(files["source"]) as z:
        for name in z.namelist():
            if name.startswith(prefix + "src/") or name in (prefix+"LICENSE", prefix+"docs/apache-2.0.txt"):
                z.extract(name, tool)
    (tool / prefix).rename(source)
    verify(cc, source)
    system = Path(os.environ["SystemRoot"]) / "System32"
    with ZipFile(files["node"]) as z:
        z.extractall(tool)
    with ZipFile(files["go"]) as z:
        z.extractall(tool)
    # The Go SDK tests import goleak. Keep the Go tool offline even during
    # the first build. The pinned inputs are also verified by go.sum.
    proxy = tool / "go-proxy"
    module = proxy / "go.uber.org/goleak/@v"
    module.mkdir(parents=True)
    (module / "v1.3.0.info").write_bytes(b'{"Version":"v1.3.0","Time":"2023-10-24T16:28:03Z"}')
    for extension in ("mod", "zip"):
        shutil.copyfile(files["goleak-" + extension], module / ("v1.3.0." + extension))
    node = next(tool.glob("node-v*-win-x64"))
    py = tool / "py"
    # A Windows venv launcher spawns another python.exe. Use the real
    # interpreter so process ownership and PID assertions stay meaningful.
    with ZipFile(files["python"]) as z:
        for member in z.namelist():
            if not member.endswith("._pth"):  # allow the host's per-project PYTHONPATH
                z.extract(member, py)
    with ZipFile(files["websockets"]) as z:
        z.extractall(py / "Lib/site-packages")
    # Older Windows tar.exe builds cannot decode zstd. The pinned Python can.
    unpack = """import sys, tarfile
with tarfile.open(sys.argv[1], 'r:zst') as archive:
    for name in sys.argv[3:]:
        archive.extract(name, sys.argv[2], filter='data')
"""
    subprocess.run([py / "python.exe", "-I", "-B", "-c", unpack, files["openssl"], tool,
                    *("ucrt64/" + name for name in OPENSSL_FILES)], check=True, timeout=90)
    ssl = tool / "ucrt64"
    git = Path(shutil.which("git")).resolve().parent
    paths = (py, node, tool / "go/bin", ssl / "bin", git, system,
             system / "WindowsPowerShell/v1.0", system.parent)
    env = {k: v for k, v in os.environ.items() if k.upper() in {
        "SYSTEMROOT", "WINDIR", "COMSPEC", "PATHEXT", "SYSTEMDRIVE", "OS", "PROCESSOR_ARCHITECTURE",
        "NUMBER_OF_PROCESSORS", "HTTP_PROXY", "HTTPS_PROXY", "NO_PROXY", "SSL_CERT_FILE"}}
    home = work / "home"
    home.mkdir()
    env.update(PATH=os.pathsep.join(map(str, paths)), FTLC=str(cc), FTLC_SOURCE=str(source),
               RUTIS_OPENSSL_DIR=str(ssl / "bin"), OPENSSL_CONF=str(ssl / "etc/ssl/openssl.cnf"),
               PYTHONHOME=str(py), PYTHONDONTWRITEBYTECODE="1", PYTHONNOUSERSITE="1", PYTHONUTF8="1",
               HOME=str(home), USERPROFILE=str(home), TEMP=str(home), TMP=str(home),
               LOCALAPPDATA=str(home), APPDATA=str(home), GIT_CONFIG_NOSYSTEM="1",
               GIT_CONFIG_GLOBAL=os.devnull, GOTOOLCHAIN="local", GOENV="off", GOFLAGS="-buildvcs=false",
               GOPATH=str(home / "go"), GOCACHE=str(home / "go-build"), GOPROXY=proxy.as_uri(),
               NPM_CONFIG_CACHE=str(cache / "npm"), NPM_CONFIG_UPDATE_NOTIFIER="false")
    return env, py / "python.exe", node, source


def snapshot(work):
    # No npm ci in a developer's checkout. No local build products in the private tree.
    for name in ("cpp", "python/rutis", "go/rutis", "node/rutis", "node/rutis-runtime",
                 "bun/rutis-bun", "swift/rutis", "specs/config-schema", "tests/fixtures/persisted", "crates/rutis-loader/tests/fixtures",
                 "crates/rutis-bridge/src/runtime/testing","crates/rutis-host/tests/config"):
        shutil.copytree(ROOT / name, work / name, ignore=shutil.ignore_patterns(
            "target", "archive", "node_modules", "__pycache__", "*.pyc", ".venv", ".git", ".rutis", ".build", ".swiftpm", "dist"))
    (work / "docs").mkdir()
    for name in ("LICENSE", "docs/guarantees.en.md", "docs/guarantees.json", "Package.swift",
                 "docs/design-cpp-transition-2026-12-31.md", "docs/design-cpp-transition-2026-12-31.en.md"):
        shutil.copyfile(ROOT / name, work / name)


def run(work, cache, offline, project, log, output_dir):
    snapshot(work)
    env, python, node, source = inputs(work, cache, offline)
    cc = env["FTLC"]
    before = tree_digest(source, source.rglob("*"))
    report = {"inputs": LOCK, "upstream_before": before, "bootstrap_python": sys.version,
              "platform": platform.platform(), "steps": []}

    def step(label, *cmd, timeout=300):
        print("Running", label, flush=True)
        print("\n$", subprocess.list2cmdline([str(p) for p in cmd]), file=log, flush=True)
        start = time.monotonic()
        p = subprocess.run(cmd, cwd=work, env=env, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, timeout=timeout)
        output = p.stdout.decode("utf8", errors="replace").replace("\r\n", "\n")
        print(output, file=log, flush=True)
        if p.returncode or any(line.startswith("SKIP") for line in output.splitlines()):
            raise SystemExit(f"{label} failed or skipped tests\n{output[-1800:]}")
        report["steps"].append({"name": label, "seconds": round(time.monotonic()-start, 3)})
        return output

    def script(label, path, *args, timeout=300):
        return step(label, python, "-B", "cpp/" + path, *args, timeout=timeout)

    try:
        version = step("FTLC", cc, "--version").splitlines()[0]
        if "ftlc " + LOCK["version"] + " (x64-windows" not in version:
            raise SystemExit("Unexpected FTLC target or version")
        step("Node dependencies", node/"node.exe", node/"node_modules/npm/bin/npm-cli.js",
             "ci", "--prefix", "node/rutis-runtime", "--ignore-scripts", "--omit=dev",
             "--no-audit", "--no-fund", *(["--offline"] if offline else []))
        step("Node SDK test links", node/"node.exe", node/"node_modules/npm/bin/npm-cli.js",
             "ci", "--prefix", "node/rutis", "--ignore-scripts", "--no-audit", "--no-fund", "--offline")
        step("Python SDK dependencies", python, "-c", "import websockets.sync.client")
        report["versions"] = {
            "ftlc": version,
            "python": step("Python", python, "--version").strip(),
            "openssl": step("TLS", Path(env["RUTIS_OPENSSL_DIR"]) / "openssl.exe", "version").strip(),
            "node": step("Node", node/"node.exe", "--version").strip(),
            "go": step("Go", source.parent/"go/bin/go.exe", "version").strip(),
        }
        step("Go SDK dependencies", source.parent/"go/bin/go.exe", "-C", "go/rutis", "mod", "download", "go.uber.org/goleak")
        env["GOPROXY"] = "off"
        output = script("Release and host suite", "build_ftlc.py", "--release", "--test", timeout=1200)
        groups = """extensions value core architecture promises subtrees lifetime native-async native embedding versions
                    instances source-modules module-sdk packages transcripts plugin-workflow package-upgrade remote
                    event-frames framework python-host dev-watch multilang go-host configuration-api configuration
                    patches session-soak node-faults policy channels custom-channel discovery protocol-values wire-py wire-node wire-go
                    telemetry runtime-takeover process-python process-node process-go stop-signals local-control
                    events-python-python events-python-node-leaf events-node-python events-node-leaf-node events-go-python
                    contract-types debug-py managed-py managed-node sdk-test-py sdk-test-node sdk-test-go
                    reload-py reload-node reload-go cordis row-errors late-go late-node late-cordis""".split()
        required = groups + ["node_links wss", "remote go", "remote node", "runtime_lease", "devices"]
        passed = set(output.splitlines())
        for key in required:
            if "PASS " + key not in passed:
                raise SystemExit(f"Missing test result: {key}")
        report["host_tests"] = groups
        script("Toolchain guards", "tests/toolchain.py")
        if project:
            script("Project build", "project/build.py", timeout=600)
            script("Project tests", "tests/project.py", "--python", "--report", "comparison.json")
            report["project"] = json.loads((work / "comparison.json").read_bytes())
        script("Package and cold invocation", "package_ftlc.py", "--out", SDK, "--demo-out", "demos")
        # Simulate the other Git checkout convention in the disposable copy.
        for name in ("LICENSE", "cpp/rust-sdk/LICENSE", "python/rutis/rutis/__init__.py"):
            file = work / name
            data = file.read_bytes()
            file.write_bytes(data.replace(b"\r\n", b"\n") if b"\r\n" in data
                             else data.replace(b"\n", b"\r\n"))
        script("Repack with alternate line endings", "package_ftlc.py", "--out", "repacked.zip")
        check(digest(work / "repacked.zip"), digest(work / SDK), "SDK with alternate line endings")
    finally:
        verify(cc, source)
        report["upstream_after"] = tree_digest(source, source.rglob("*"))
        check(report["upstream_after"], before, "upstream after build")
    bundle = work / SDK
    with ZipFile(bundle) as archive:
        required = {"LICENSE", "FTLC-LICENSE", "docs/apache-2.0.txt", "OPENSSL-LICENSE",
                    "bin/rutis-host.exe", "bin/libcrypto-4-x64.dll", "bin/libssl-4-x64.dll"}
        if archive.testzip() or required.difference(archive.namelist()):
            raise SystemExit("SDK integrity or license check failed")
    report["sdk_sha256"] = digest(bundle)
    check((work / (SDK+".sha256")).read_text().split()[0], report["sdk_sha256"], SDK)
    (work / "report.json").write_text(json.dumps(report, indent=2)+"\n", encoding="utf8")
    for name in (SDK, SDK+".sha256", "report.json"):
        (work / name).replace(output_dir / name)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--offline", action="store_true", help="require a primed download and npm cache")
    parser.add_argument("--host-only", action="store_true", help="omit the separate project editor")
    parser.add_argument("--out", type=Path, default=OUT, help="output and temporary build directory")
    parser.add_argument("--cache", type=Path, default=OUT/"cache")
    args = parser.parse_args()
    if os.name != "nt" or platform.machine().lower() not in ("amd64", "x86_64") or sys.maxsize < 2**32:
        parser.error("requires Windows x64 and 64-bit Python")
    if sys.version_info < (3, 12) or not shutil.which("git"):
        parser.error("requires Python 3.12+ and Git")
    out=args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    print("Log:", out / "build.log", flush=True)
    with tempfile.TemporaryDirectory(dir=out) as tmp, (out/"build.log").open("w", encoding="utf8") as log:
        run(Path(tmp), args.cache.resolve(), args.offline, not args.host_only, log, out)
    print("PASS verified upstream, tests and SDK", out / SDK)


if __name__ == "__main__":
    main()
