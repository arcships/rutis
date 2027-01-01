"""Build six small clients from an installed SDK. Exercise each in a fresh working directory."""
import argparse
from collections import Counter
import ctypes
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.request

HERE = Path(__file__).resolve().with_name("apps")
WIN = os.name == "nt"
MAC = sys.platform == "darwin"
CLIENTS = ("python", "node", "bun", "go", "kotlin", "swift")


def sha256(path):
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def kotlin(cache, fetch):
    # Never glob the build directory. A local application jar on this
    # classpath could mask missing code in the installed binding.
    deps = json.loads(HERE.with_name("kotlin.lock.json").read_bytes())
    cache.mkdir(parents=True, exist_ok=True)
    jars = []
    for url, expected in deps.items():
        path = cache / Path(url).name
        if not path.exists() and fetch:
            with tempfile.TemporaryDirectory(dir=cache) as work:
                tmp = Path(work) / path.name
                with (urllib.request.urlopen("https://repo.maven.apache.org/maven2/" + url,
                                             timeout=120) as response, tmp.open("wb") as target):
                    shutil.copyfileobj(response, target)
                if sha256(tmp) != expected:
                    raise ValueError("unexpected Maven download " + path.name)
                tmp.replace(path)
        if not path.is_file() or sha256(path) != expected:
            raise ValueError(f"missing or changed {path.name}. Use --fetch-kotlin with an empty cache")
        jars.append(str(path))
    [plugin] = [p for p in jars if Path(p).name.startswith("kotlin-serialization-compiler-plugin-")]
    os.environ.update(RUTIS_KOTLIN_LIBS=os.pathsep.join(jars), RUTIS_KOTLIN_SERIALIZATION=plugin)


def alive(pid):
    if WIN:
        kernel = ctypes.WinDLL("kernel32")
        kernel.OpenProcess.restype = ctypes.c_void_p
        handle = kernel.OpenProcess(0x100000, 0, pid)
        if not handle:
            return False
        try:
            return kernel.WaitForSingleObject(ctypes.c_void_p(handle), 0) == 258
        finally:
            kernel.CloseHandle(ctypes.c_void_p(handle))
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    return True


def audit(root, pid):
    records = [line.split() for line in (root / "lifecycle").read_text().splitlines()]
    # One eager runtime per application instance. Failed updates may have a
    # separate validation process, but neither it nor its generation survives.
    assert all(int(p) == pid for p, *_ in records), records
    assert Counter((op, n) for _, _, op, n in records) == Counter({
        ("load", "41"): 2, ("close", "41"): 2, ("load", "42"): 2, ("close", "42"): 2,
    }), records
    children = {int(child) for _, child, *_ in records}
    assert len(children) >= 2, records
    until = time.monotonic() + 3
    while any(alive(p) for p in children) and time.monotonic() < until:
        time.sleep(.02)
    assert not any(alive(p) for p in children), records
    return {"cycles": 2, "children": len(children), "cleanups": 4, "survivors": 0}


def swift(root, bind, env):
    out = root / "client"
    flags = ["swiftc", "-swift-version", "6", "-whole-module-optimization",
             "-I", bind / "swift/CRutisFFI/include", "-module-cache-path", root / "module-cache"]
    if env.get("SDKROOT"):
        flags += ["-sdk", env["SDKROOT"]]
    lib = root / ("RutisHost.dll" if WIN else "libRutisHost.dylib" if MAC else "libRutisHost.so")
    subprocess.run([*flags, "-emit-module", "-emit-library", "-module-name", "RutisHost",
                    "-emit-module-path", root / "RutisHost.swiftmodule", "-o", lib,
                    *sorted((bind / "swift/RutisHost").glob("*.swift"))],
                   check=True, timeout=240, cwd=root, env=env)
    if WIN:
        out = out.with_suffix(".exe")
    subprocess.run([*flags, "-parse-as-library", "-I", root, "-L", root, "-lRutisHost",
                    "-o", out, HERE / "client.swift"], check=True, timeout=120, cwd=root, env=env)
    return [out]


def client(name, root, sdk, bind, env):
    if name == "python":
        return [sys.executable, "-B", HERE / "client.py"]
    if name in ("node", "bun"):
        js = "node/rutis-host/src/ops-client.mjs" if name == "node" else "bun/src/host.ts"
        env["RUTIS_CLIENT"] = str(bind / js)
        return [name, HERE / "client.mjs"]
    if name == "go":
        env.update(GOWORK="off", CGO_ENABLED="1", GOTOOLCHAIN="local", GOPROXY="off",
                   CGO_CFLAGS=f'"-I{sdk.as_posix()}/include"', CGO_LDFLAGS=f'"-L{sdk.as_posix()}/lib"')
        exe = root / ("client.exe" if WIN else "client")
        subprocess.run(["go", "build", "-tags", "rutis_cpp", "-o", exe, HERE / "client.go"],
                       cwd=bind / "go", env=env, check=True, timeout=160)
        return [exe]
    if name == "swift":
        return swift(root, bind, env)
    if name == "kotlin":
        jars = env["RUTIS_KOTLIN_LIBS"]
        cmd = ["java", "-Xmx1g", "-cp", jars, "org.jetbrains.kotlin.cli.jvm.K2JVMCompiler",
               "-no-stdlib", "-no-reflect", "-classpath", jars, "-jvm-target", "17",
               "-opt-in=kotlinx.serialization.ExperimentalSerializationApi",
               "-Xplugin=" + env["RUTIS_KOTLIN_SERIALIZATION"], bind / "kotlin",
               HERE / "Client.kt", "-d", root / "client.jar"]
        subprocess.run(cmd, cwd=root, env=env, check=True, timeout=180)
        return ["java", "-cp", str(root / "client.jar") + os.pathsep + jars, "ClientKt"]
    raise ValueError(name)


def trial(name, root, sdk):
    bind = sdk / "share/rutis/bindings"
    lib = sdk / ("bin" if WIN else "lib")
    ffi = lib / ("rutis_ffi.dll" if WIN else "librutis_ffi.dylib" if MAC else "librutis_ffi.so")
    env = os.environ.copy()
    paths = [p for p in env["PATH"].split(os.pathsep) if p and not any(
        (Path(p) / (tool + (".exe" if WIN else ""))).is_file() for tool in ("cargo", "rustc"))]
    env.update(PATH=os.pathsep.join(map(str, [lib, *paths])),
               RUTIS_NAPI_ADDON=str(lib / "rutis_napi.node"), RUTIS_FFI_LIB=str(ffi),
               PYTHONPATH=str(sdk / "python"), RUTIS_PYTHON_PATH=str(sdk / "python"),
               PYTHONDONTWRITEBYTECODE="1", PYTHONNOUSERSITE="1",
               RUTIS_NODE_RUNTIME=str(bind / "node/rutis-runtime"))
    if not WIN:
        var = "DYLD_LIBRARY_PATH" if MAC else "LD_LIBRARY_PATH"
        env[var] = os.pathsep.join([str(lib), str(root), env.get(var, "")]).rstrip(os.pathsep)
    if name == "python":
        runtime = {"node": {"runtime": env["RUTIS_NODE_RUNTIME"]}}
        plugin = (HERE / "plugin.mjs").read_text().replace("SDK", (bind / "node/rutis/src/index.mjs").as_uri())
        (root / "plugin.mjs").write_text(plugin)
        (root / "package.json").write_text('{"type":"module"}')
    else:
        runtime = {"py": {"python": sys.executable}}
        shutil.copyfile(HERE / "plugin.py", root / "plugin.py")
    (root / "rutis.json").write_text(json.dumps({"id": "application", "runtimes": runtime, "rows": []}))
    cmd = client(name, root, sdk, bind, env)
    for tool in ("cargo", "rustc"):
        assert not shutil.which(tool, path=env["PATH"]), tool
    # Allow CPU emulation to stretch the outer watchdog only. Plugin and
    # shutdown deadlines are exercised at their original values inside.
    watchdog = 70 * max(1, int(env.get("RUTIS_TEST_TIME_SCALE", "1")))
    with subprocess.Popen(cmd, cwd=root, env=env, stdout=subprocess.PIPE, text=True) as child:
        try:
            out, _ = child.communicate(timeout=watchdog)
        except subprocess.TimeoutExpired:
            child.kill()
            child.communicate()
            raise
        assert child.returncode == 0 and f"ok {child.pid}" in out, (cmd[0], child.returncode, out)
        result = audit(root, child.pid)
    print(f"{name}: installed client, service callbacks, reload, rollback, watch, two clean exits", flush=True)
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("sdk", type=Path, help="cmake --install prefix")
    parser.add_argument("clients", nargs="*", default=CLIENTS)
    parser.add_argument("--kotlin-cache", type=Path, help="directory for the pinned compiler and JNA")
    parser.add_argument("--fetch-kotlin", action="store_true", help="populate missing jars from Maven Central")
    parser.add_argument("--report", type=Path)
    args = parser.parse_args()
    if not __debug__ or not set(args.clients) <= set(CLIENTS) or len(args.clients) != len(set(args.clients)):
        parser.error("enable assertions and select each supported client at most once")
    if args.fetch_kotlin and not args.kotlin_cache:
        parser.error("--fetch-kotlin requires --kotlin-cache")
    sdk = args.sdk.resolve(strict=True)
    lib = sdk / ("bin" if WIN else "lib")
    ffi = lib / ("rutis_ffi.dll" if WIN else "librutis_ffi.dylib" if MAC else "librutis_ffi.so")
    if args.report:
        args.report.parent.mkdir(parents=True, exist_ok=True)
        args.report.write_text('{"state":"incomplete"}\n', encoding="utf8")
    if "kotlin" in args.clients and args.kotlin_cache:
        kotlin(args.kotlin_cache.resolve(), args.fetch_kotlin)
    digest = sha256(ffi)
    result = {}
    for language in args.clients:
        with tempfile.TemporaryDirectory(prefix="rutis client ") as tmp:
            result[language] = trial(language, Path(tmp), sdk)
    if sha256(ffi) != digest:
        raise ValueError("the tested library changed during execution")
    if args.report:
        proof = dict(state="complete", platform=sys.platform, library=digest, clients=result,
                     all_clients=set(result) == set(CLIENTS),
                     pinned_kotlin=bool("kotlin" in result and args.kotlin_cache))
        args.report.write_text(json.dumps(proof, indent=2) + "\n", encoding="utf8")
