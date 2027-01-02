"""Run the C++ promise matrix. Only executed, assertion-enabled cases give credit."""
import argparse
from functools import lru_cache
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import runpy
import shutil
import subprocess
import sys
import time
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[1]
REGISTER = ROOT / "docs/guarantees.json"
SKIP = re.compile(r"(?im)^\s*(?:#\s*)?(?:skip(?:ped)?\b|not run\b)|\b[1-9]\d* skipped\b")
SYSTEM = {"win32": "windows", "linux": "linux", "darwin": "macos"}.get(sys.platform, sys.platform)


def unique(pairs):
    table = {}
    for name, value in pairs:
        if name in table:
            raise ValueError(f"duplicate registry field {name}")
        table[name] = value
    return table


def load():
    registry = json.loads(REGISTER.read_bytes(), object_pairs_hook=unique)
    if registry["schema"] != 1 or SYSTEM not in registry["platforms"]:
        raise ValueError(f"unregistered schema or platform {SYSTEM}")
    baseline = json.loads((ROOT / "cpp/tests/fixtures/config-reference.json").read_bytes())
    if registry["baseline"] != baseline["baseline"] or len(baseline["config"]) != 23:
        raise ValueError("config reference must cover the same revision and 23 admission cases")
    seen = set()
    suites = registry["suites"]
    for kind in ("core", "sdk"):
        for row in registry[kind]:
            key = row["id"]
            if key in seen or key.startswith("sdk/") != (kind == "sdk"):
                raise ValueError(f"duplicate or misplaced {key}")
            seen.add(key)
            if not row["tests"] or set(row["tests"]) - suites.keys():
                raise ValueError(f"{key} has missing test bindings")
    for name, suite in suites.items():
        source = (ROOT / suite["source"]).resolve()
        if not source.is_relative_to(ROOT / "cpp/tests") or not source.is_file():
            raise ValueError(f"{name} has no test source")
        if not re.fullmatch(r"[a-z0-9-]+", name) or suite["tier"] not in ("pr", "full"):
            raise ValueError(f"unknown suite or tier {name}")
        if not suite.get("pass") and not suite.get("matrix"):
            raise ValueError(f"{name} has no completion checks")
    return registry


@lru_cache
def matrix():
    return runpy.run_path(str(ROOT / "cpp/tests/event_matrix.py"))


def check_events(suite, output):
    spec = matrix()
    lanes = suite["matrix"]
    peer = lanes == "python-python"
    examples = spec["CASES"]
    total = re.search(r"^(\S+) (\S+) (\d+) passed 0 failed \[\]$", output, re.M)
    if not total or total[1] + "-" + total[2] != lanes:
        raise ValueError(f"missing event summary for {lanes}")
    expected = {i: item["case"] for i, item in enumerate(examples)
                if spec["applicable"](item, total[1], total[2], peer)}
    actual = re.findall(r"^PASS (\d+) (.+)$", output, re.M)
    if not expected or {int(n): case for n, case in actual} != expected or len(actual) != len(expected) or int(total[3]) != len(expected):
        raise ValueError(f"incomplete or duplicate event receipts for {lanes}")
    return sorted(expected.values())


def result(case, suite):
    if case is None:
        return {"status": "missing", "reason": "no CTest result"}
    output = case.findtext("system-out", "").replace("\r\n", "\n")
    row = {"seconds": float(case.get("time", "0"))}
    if case.find("failure") is not None or case.find("error") is not None or case.get("status") == "fail":
        return dict(row, status="failed", reason="see tests.xml and run.log")
    if case.find("skipped") is not None or case.get("status") != "run" or SKIP.search(output):
        return dict(row, status="skipped", reason="skipped, disabled or not run")
    receipts = [line[5:].strip() for line in output.splitlines() if line.startswith("PASS ")]
    for want in suite.get("pass", ()):
        if not any(line == want or line.startswith(want + " ") or line.startswith(want + ",") for line in receipts):
            return dict(row, status="failed", reason=f"no completion receipt for {want}")
    if "matrix" in suite:
        try:
            row["events"] = check_events(suite, output)
        except ValueError as error:
            return dict(row, status="failed", reason=str(error))
    row["receipts"] = len(receipts)
    row["status"] = "passed"
    return row


def grade(registry, selected, cases):
    checks = {}
    for name in selected:
        suite = registry["suites"][name]
        checks[name] = result(cases.get(name), suite)
    rows = []
    events = set()
    for check in checks.values():
        if check["status"] == "passed":
            events.update(check.get("events", ()))
    for kind in ("core", "sdk"):
        for item in registry[kind]:
            pending = [name for name in item["tests"] if name not in checks]
            failed = [name for name in item["tests"] if name in checks and checks[name]["status"] != "passed"]
            status = "incomplete" if pending else "passed"
            if failed:
                status = "blocked"
            entry = dict(id=item["id"], category=kind, baseline_status=item["status"],
                         issue=item["issue"], status=status, pending=pending, failed=failed)
            if item.get("difference"):
                entry["difference"] = item["difference"]
                entry["approval"] = item.get("approval")
            rows.append(entry)
    blockers = [row["id"] for row in rows if row["status"] != "passed" or
                (row.get("difference") and not row.get("approval"))]
    return {"checks": checks, "events": sorted(events), "promises": rows, "local_blockers": blockers}


def capture(*command, cwd=ROOT):
    return subprocess.run(command, cwd=cwd, text=True, capture_output=True, encoding="utf8",
                          errors="replace", check=True).stdout


def normalized_digest(data):
    # Reports produced from Git's Windows and Unix checkouts must agree.
    if b"\0" not in data:
        data = data.replace(b"\r\n", b"\n")
    return hashlib.sha256(data)


def source_id():
    digest = hashlib.sha256()
    files = capture("git", "ls-files", "-z", "--cached", "--others", "--exclude-standard",
                    "--", "cpp", "CMakeLists.txt", "docs/guarantees.json", "docs/guarantees*.md",
                    "docs/design-cpp-transition-*.md", "python/rutis", "node/rutis*",
                    "bun/rutis-bun", "go/rutis", "swift/rutis", "Package.swift", "kotlin/rutis",
                    "crates/rutis-bridge/src/runtime/testing", "crates/rutis-ffi/include",
                    "crates/rutis-ops/manifest.json", "crates/rutis-loader/tests/fixtures",
                    "crates/rutis-host/tests/config/test_command.rs", ".github/workflows/cpp.yml",
                    "tests/fixtures/persisted", "specs", "tools/check-guarantees.mjs")
    for rel in sorted(set(files.split("\0"))):
        source = ROOT / rel
        if not rel or not source.is_file() or rel.startswith("cpp/archive/"):
            continue
        digest.update(rel.encode() + b"\0" + normalized_digest(source.read_bytes()).digest())
    return {"revision": capture("git", "rev-parse", "HEAD").strip(),
            "sources_sha256": digest.hexdigest(),
            "registry_sha256": normalized_digest(REGISTER.read_bytes()).hexdigest()}


def fingerprint(build):
    compiler = dict(re.findall(r"^((?:CMAKE_CXX_COMPILER|CMAKE_GENERATOR|RUTIS_[A-Z_]+)):(?:FILEPATH|BOOL|INTERNAL)=(.+)$",
                               (build / "CMakeCache.txt").read_text(encoding="utf8"), re.M))
    versions = {"python": platform.python_version(), "ctest": capture("ctest", "--version").splitlines()[0]}
    for cmd, arg in (("node", "--version"), ("bun", "--version"), ("go", "version"), ("openssl", "version")):
        if shutil.which(cmd):
            versions[cmd] = capture(cmd, arg).strip().splitlines()[0]
    for config in build.glob("CMakeFiles/*/CMakeCXXCompiler.cmake"):
        values = re.findall(r'set\(CMAKE_CXX_COMPILER_(ID|VERSION) "(.*?)"\)', config.read_text(encoding="utf8"))
        if values:
            versions["cxx"] = dict(values)
    return {**source_id(),
            "platform": SYSTEM, "arch": platform.machine(), "tools": versions, "cmake": compiler}


def parse_results(path):
    cases = {}
    if path.exists():
        for case in ET.parse(path).iter("testcase"):
            name = case.get("name")
            if name in cases:
                raise ValueError(f"duplicate CTest result {name}")
            cases[name] = case
    return cases


def inventory_issues(inventory, cases):
    # CTest can exit 0 when an entire test is disabled or skipped.
    names = [test["name"] for test in inventory["tests"]]
    if len(set(names)) != len(names):
        raise ValueError("duplicate CTest entries")
    issues = {name: "missing test" for name in set(names) - cases.keys()}
    issues.update({name: "unexpected result" for name in cases.keys() - set(names)})
    for name, case in cases.items():
        if (case.get("status") != "run" or any(case.find(tag) is not None
                                                for tag in ("failure","skipped","error"))):
            issues[name] = "failed, disabled or skipped"
    return issues


def binaries(inventory):
    # Pin the exact host and library exercised, even in a multi-config build.
    files = {}
    for item in inventory["tests"]:
        for arg in item.get("command", ()):
            path = Path(arg)
            if path.name in {"rutis-host", "rutis-host.exe", "rutis_ffi.dll", "librutis_ffi.so",
                              "librutis_ffi.dylib", "rutis-event-world", "rutis-event-world.exe"} and path.is_file():
                paths = files.setdefault(path.name, set())
                paths.add(path.resolve())
    for name, paths in files.items():
        if len(paths) != 1:
            raise ValueError(f"inconsistent CTest binaries for {name}")
    return {name: hashlib.sha256(next(iter(paths)).read_bytes()).hexdigest() for name, paths in files.items()}


def summarize(report):
    passed = sum(r["status"] == "passed" for r in report["promises"])
    successful = sum(r["status"] == "passed" for r in report["checks"].values())
    lines = [f'{successful}/{len(report["checks"])} selected suites passed',
             f'{passed}/{len(report["promises"])} promise scenarios complete on this platform',
             f'{len(report["events"])} different event examples ran']
    for name, result in report["checks"].items():
        if result["status"] != "passed":
            lines.append(f'{name} {result["status"]} ({result["reason"]})')
    for name, reason in report["ctest_issues"].items():
        if name not in report["checks"]:
            lines.append(f"{name} {reason}")
    if report["local_blockers"]:
        lines.append("Local release blockers " + ", ".join(report["local_blockers"]))
    return "\n".join(lines)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--tier", choices=("pr", "full"), default="pr")
    parser.add_argument("--config", default="Release")
    parser.add_argument("--out", type=Path)
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument("--all", action="store_true", help="also run all other configured CTest cases")
    args = parser.parse_args()
    if not __debug__ or os.environ.get("PYTHONOPTIMIZE") or args.jobs < 1:
        parser.error("enable Python assertions and use a positive job count")
    registry = load()
    selected = {name: suite for name, suite in registry["suites"].items()
                if args.tier == "full" or suite["tier"] == "pr"}
    build = args.build.resolve()
    output = (args.out or build / ("evidence-" + args.tier)).resolve()
    output.mkdir(parents=True, exist_ok=True)
    # Never read stale XML from a previous run when CTest fails before starting.
    xml = output / "tests.xml"
    xml.unlink(missing_ok=True)
    destination = output / "report.json"
    destination.write_text('{"state":"incomplete"}\n', encoding="utf8")
    info = fingerprint(build)
    cmd = ["ctest", "--test-dir", str(build), "-C", args.config]
    if not args.all:
        cmd.extend(["-R", "^(" + "|".join(map(re.escape, selected)) + ")$"])
    inventory = json.loads(capture(*cmd, "--show-only=json-v1"))
    commands = {item["name"]: item.get("command", []) for item in inventory["tests"]}
    incompatible = {}
    for name, suite in selected.items():
        command = commands.get(name, [])
        if not command:
            incompatible[name] = "not configured or executable not built"
            continue
        source = ROOT / suite["source"]
        if source.suffix == ".py":
            if str(source.resolve()) not in {str(Path(v).resolve()) for v in command if v.endswith(".py")}:
                incompatible[name] = "CTest does not invoke the registered test file from this checkout"
            if "-O" in command or "-OO" in command:
                incompatible[name] = "Python assertions disabled"
        else:
            expected = {"core": "tests", "native-async": "async", "configuration-api": "configuration"}.get(name, name)
            if Path(command[0]).stem != "rutis-" + expected:
                incompatible[name] = "unexpected native executable"
    (output / "inventory.json").write_text(json.dumps(inventory, indent=2) + "\n", encoding="utf8")
    info["binaries"] = binaries(inventory)
    start = time.monotonic()
    command = [*cmd, "--output-on-failure", "--no-tests=error", "--test-output-size-passed", "131072",
               "--output-junit", str(xml), "-j", str(args.jobs)]
    with (output / "run.log").open("wb") as log:
        code = subprocess.run(command, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT).returncode
    cases = parse_results(xml)
    evidence = grade(registry, selected, {k: v for k, v in cases.items() if k not in incompatible})
    for name, reason in incompatible.items():
        evidence["checks"][name]["reason"] = reason
    issues = inventory_issues(inventory, cases)
    if args.all and args.tier == "full":
        from verification import gate
        try:
            command = commands.get("protocols", [])
            gate.require(command and Path(command[0]).stem == "rutis-protocols", "missing protocol executable")
            info["protocols"] = gate.receipts(cases, result)
            binary = Path(command[0])
            raw = gate.refinement.capture(binary.with_name("rutis-projection"+binary.suffix))
            (output/"projection.txt").write_bytes(raw)
            info["projection_sha256"] = hashlib.sha256(raw).hexdigest()
        except (OSError, KeyError, ValueError, subprocess.SubprocessError) as exc:
            issues["protocols"] = str(exc)
    if info["binaries"] != binaries(inventory):
        issues["binaries"] = "the host or embedding library changed during the test"
    if info["sources_sha256"] != source_id()["sources_sha256"]:
        issues["sources"] = "inputs changed during the test"
    report = dict(info, **evidence, state="complete", baseline=registry["baseline"],
                  all_tests=args.all, ctest_issues=issues,
                  tier=args.tier, seconds=round(time.monotonic() - start, 3), ctest_exit=code,
                  total_ctest=len(cases), release_decision="requires cross-platform review")
    failed = bool(issues) or code != 0 or any(check["status"] != "passed" for check in report["checks"].values())
    if args.tier == "full" and set(report["events"]) != {item["case"] for item in matrix()["CASES"]}:
        failed = True
        report["local_blockers"].append("events/coverage")
    report["result"] = "failed" if failed else "passed"
    destination.write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf8")
    print(summarize(report))
    print(destination)
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
