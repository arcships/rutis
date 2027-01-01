"""Keep the exact developer-facing contract in both transition guides executable."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
GUIDES = [ROOT / f"docs/design-cpp-transition-2026-12-31{suffix}.md" for suffix in ("", ".en")]
BINDING = '''from rutis.host import Host, RutisFFIError

with Host.start(config={"id": "demo", "rows": []}) as host:
    host.register_service("echo", lambda method, data: b"handled " + data, methods=["ping"])
    print(host.call("echo", "ping", [7]))
    try:
        host.call("echo", "missing")
    except RutisFFIError as error:
        print(error.code, str(error))'''
ANSWER = """handled 7
3002 [3002 no_method] echo has no method missing"""
AUTHOR = [
    ("new demo", 0, "created demo (app)"),
    ("-C demo plugin counter", 0, "created cpp:counter"),
    ("-C demo test", 0, "PASS counter.json:1 counter.value"),
    ("-C demo invoke counter.next", 0, "1"),
    ("-C demo plugin counter", 1, "rutis: name already in use: counter"),
    ("-C demo plugin helper --lang py", 0, "created py:helper"),
]
OPERATOR = [
    ("-C demo verify", 0, "verified rutis.lock"),
    ("-C demo add absent@1.0.0", 1, "rutis: no compatible package: absent (1.0.0)"),
    ("-C demo verify", 0, "verified rutis.lock"),
]
ASSEMBLER = [
    (["invoke", "greeter.hello", '["Ada"]', "local/rutis.json"], 0, '"Hello, Ada!"'),
    (["invoke", "greeter.missing", "[]", "local/rutis.json"], 1, "rutis-host: greeter has no method missing"),
    (["types", "missing.json"], 1, "rutis-host: types: cannot open missing.json"),
    (["status", "local", "--timeout", "1"], 1, "rutis-host: no running host for this project and user"),
]


def recorded(lang, body):
    block = f"```{lang}\n{body}\n```"
    for guide in GUIDES:
        if guide.read_text("utf8").count(block) != 1:
            raise AssertionError(f"{guide.name} needs this exact transcript once\n{block}")


def execute(command, result, expected, cwd, env):
    outcome = subprocess.run(command, cwd=cwd, env=env, capture_output=True, encoding="utf8",
                             errors="replace", timeout=90)
    want = expected + "\n"
    pair = ("", want) if result else (want, "")
    if outcome.returncode != result or (outcome.stdout, outcome.stderr) != pair:
        raise AssertionError((command, outcome.returncode, outcome.stdout, outcome.stderr, result, pair))


def tool_transcript(cases):
    return "\n".join(f"$ python tools/rutis.py {cmd}\n{expected}" for cmd, _, expected in cases)


def commands():
    for args, _, expected in ASSEMBLER:
        yield "$ rutis-host " + " ".join(f"'{s}'" if s.startswith("[") else s for s in args)
        yield expected


def check(host, sdk, minimal, ffi, path):
    env = dict(os.environ, RUTIS_REGISTRY=str(path / "registry"), RUTIS_CACHE=str(path / "cache"),
               RUTIS_HOST=str(host), PYTHONDONTWRITEBYTECODE="1", PYTHONNOUSERSITE="1")
    package = sdk / "python" if (sdk / "python/rutis").is_dir() else ROOT / "python/rutis"
    env.update(RUTIS_PYTHON_PATH=str(package), PYTHONPATH=str(package))
    for cases in (AUTHOR, OPERATOR):
        recorded("console", tool_transcript(cases))
        for cmd, code, want in cases:
            execute([sys.executable, "-B", sdk / "tools/rutis.py", *cmd.split()], code, want, path, env)
    # A fresh project path avoids contacting a developer's running host.
    shutil.copytree(ROOT / "cpp/examples/local", path / "local", ignore=shutil.ignore_patterns(
        "__pycache__", ".rutis*", "node_modules"))
    recorded("console", "\n".join(commands()))
    for args, code, want in ASSEMBLER:
        execute([host, *args], code, want, path, env)

    recorded("text", "answer=42 cleaned=1")
    if minimal:
        execute([minimal.resolve(strict=True)], 0, "answer=42 cleaned=1", path, env)
    recorded("python", BINDING)
    recorded("text", ANSWER)
    if ffi:
        env["RUTIS_FFI_LIB"] = str(ffi.resolve(strict=True))
        execute([sys.executable, "-B", "-c", BINDING], 0, ANSWER, path, env)
    print("PASS developer transcripts, 13 commands, failures and recovery"
          + (", Core" if minimal else "") + (", application binding" if ffi else ""))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("host", type=Path)
    parser.add_argument("--sdk", type=Path, default=ROOT / "cpp")
    parser.add_argument("--minimal", type=Path)
    parser.add_argument("--ffi", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="rutis transcript ") as directory:
        check(args.host.resolve(strict=True), args.sdk.resolve(strict=True), args.minimal,
              args.ffi, Path(directory))
