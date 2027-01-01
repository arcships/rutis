"""Exercise the SDKs' original plugin test tools against a C++ host."""
from pathlib import Path
import json
import os
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
HOST = Path(sys.argv[1]).resolve()
ENV = dict(os.environ, RUTIS_HOST=str(HOST), PYTHONPATH=str(ROOT/"python/rutis"),
           PYTHONDONTWRITEBYTECODE="1")
ENV.pop("RUTIS_CHANNEL_TOKEN", None)
ENV.pop("RUTIS_TEST_CONTROL", None)
REFERENCE = ROOT/"crates/rutis-host/tests/config/test_command.rs"


def run(cwd, *command):
    subprocess.run(command, cwd=ROOT/cwd, check=True, timeout=270, env=ENV)


def driver(cwd, *args, code=0):
    result = subprocess.run([HOST, "test", *args], cwd=cwd, timeout=50, text=True,
                            encoding="utf-8", capture_output=True, env=ENV)
    assert result.returncode == code, (args, result.returncode, result.stdout, result.stderr)
    assert not result.stdout, result.stdout
    return result.stderr.strip()


def original(lang, folder):
    # Reuse the original Rust end-to-end drivers as text fixtures, including
    # the assertions on their output. Running them never invokes cargo.
    spec = REFERENCE.read_text(encoding="utf-8")
    if lang == "python":
        for name in ("weather", "tester"):
            src = spec.split(f'const PY_{name.upper()}: &str = r#"', 1)[1].split('"#;', 1)[0]
            (folder/f"{name}_plugin.py").write_text(src, encoding="utf-8")
        command = ["tester_plugin", "--", sys.executable, "-m", "rutis", folder]
        row = "weather_plugin"
    else:
        for name in ("weather", "forecast", "user", "tester"):
            src = spec.split(f'let {name} = format!(', 1)[1].split('"', 1)[1].split('",\n', 1)[0]
            src = re.sub(r"\\\n\s+", "", src).replace("\\n", "\n")
            for plugin in ("weather", "forecast", "user"):
                src = src.replace("{" + plugin + ":?}", json.dumps(str(folder/f"{plugin}.mjs")))
            src = src.format(sdk=(ROOT/"node/rutis/src/index.mjs").as_uri())
            (folder/f"{name}.mjs").write_text(src, encoding="utf-8")
        (folder/"package.json").write_text("{}", encoding="utf-8")
        command = [folder/"tester.mjs", "--", "node", ROOT/"node/rutis-runtime/src/runner.mjs",
                   folder/"package.json"]
        row = "weather"
    for _ in range(2):
        lines = driver(folder, *command).splitlines()
        expected = dict(loaded=row, said=["sunny in Oslo", "sunny in Bergen"],
                        after=[], refused=f"{row}: config: city is required")
        assert "RESULT " + json.dumps(expected, separators=(",", ":")) in lines, lines
        if lang == "node":
            assert spec.split('const OPTIONS: &str = r#"', 1)[1].split('"#;', 1)[0] in lines, lines
        assert not any(line.startswith("rutis-host:") for line in lines), lines
    print("original", lang, "driver twice with isolated load, events, update, unload, rejection and exit OK")


def isolated(lang):
    with tempfile.TemporaryDirectory(prefix="rutis sdk tests ") as path:
        folder = Path(path)
        invalid = b"{bad real user config"
        for name in ("rutis.json", "rutis.dev.json"):
            (folder/name).write_bytes(invalid)
        if lang == "python":
            for args in ([], ["tester"], ["tester", "--", "project"], ["a", "b", "--", "node", "project"],
                         ["tester", "--channel"], ["--channel", "fd:3"]):
                text = driver(folder, *args, code=1)
                assert text == ("rutis-host: usage: rutis-host test <plugin> -- <runtime command...> <project>\n"
                                "       rutis-host test <plugin> --channel <channel>"), text
            for channel in ("fd:97", "pipe:x", "tcp:127.0.0.1:1", "tcp:192.0.2.1:5000"):
                text = driver(folder, "tester", "--channel", channel, code=1)
                assert text.startswith(f"rutis-host: test: {channel}: "), text
            absent = str(folder/"runtime-does-not-exist")
            text = driver(folder, "tester", "--", absent, folder, code=1)
            assert absent in text and text.startswith("rutis-host: test: "), text
        original(lang, folder)
        for name in ("rutis.json", "rutis.dev.json"):
            assert (folder/name).read_bytes() == invalid
        assert not list(folder.glob(".rutis*")), list(folder.iterdir())


if __name__ == "__main__":
    for runtime in sys.argv[2:]:
        if runtime.startswith("command-"):
            isolated(runtime.split("-")[1])
        elif runtime == "python":
            run("python/rutis/tests", sys.executable, "-B", "-m", "unittest",
                "test_testing", "test_testing_on", "test_managed_timers")
        elif runtime == "node":
            run("node/rutis", "node", "--test", "--test-concurrency=2",
                *sorted(str(i.relative_to(ROOT/"node/rutis")) for i in (ROOT/"node/rutis/test").glob("testing-*.test.mjs")),
                "test/events.test.mjs", "test/plugin.test.mjs")
            run("node/rutis-runtime", "node", "--test", "test/managed-timers.test.mjs")
        elif runtime == "bun":
            run("bun/rutis-bun", "bun", "test", "test/sdk.test.ts", "test/sdk-leak.test.ts",
                "test/sdk-taken.test.ts", "test/sdk-definitions.test.ts", "test/managed-timers.test.ts")
        elif runtime == "go":
            # Exercise row id reuse in the same test host. In particular,
            # filter/throws-in-emit must report exactly one failure each time.
            run("go/rutis", "go", "test", "-count=2", "-timeout", "220s", "./rutistest")
        else:
            raise ValueError(runtime)
