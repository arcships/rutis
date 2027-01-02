"""Bind model expectations to production entry points and passing CTest receipts."""
from collections import Counter
import csv
from hashlib import sha256
import json
from pathlib import Path
import re

from . import refinement
from .check import MODELS, native_digest
from .protocols import ROOT, SPECS, JAR_SHA, MODULES, digest, matrix, outcome, require

BINDINGS = Path(__file__).with_name("bindings.tsv")
NATIVE = {
    "ModuleReload/none": ("source-modules", "unrelated request survived native reload"),
    "GraphMigration/none": ("source-modules", "cyclic graph"),
    "NativeTransaction/none": ("source-modules", "busy counter, rejection, retry"),
    "NativeTransaction/busy": ("source-modules", "busy counter, rejection, retry"),
    "NativeTransaction/cancel": ("architecture", "cancelled_writer"),
    "NativeTransaction/discard": ("source-modules", "cyclic graph"),
    "NativeTransaction/publishRejected": ("source-modules", "compiler error, migration rollback"),
    "NativeTransaction/early": ("subtrees", "completed executor copies"),
    "CallCompletion/none": ("protocols", "settlement"),
    "CallCompletion/retry": ("protocols", "settlement"),
    "CallCompletion/late": ("protocols", "cancellation"),
    "CallCompletion/keep": ("protocols", "disconnect"),
    "CallCompletion/leak": ("protocols", "cancellation"),
}


def native_expected():
    expected = {model+"/"+mutation: "violated:"+inv if inv else "ok"
                for model, mutants in MODELS.items() for mutation, inv in {"none": None, **mutants}.items()}
    require(expected.keys() == NATIVE.keys(), "missing C++ model binding")
    return expected


def bindings(path=BINDINGS):
    expected = {(group, name): want for group in MODULES for name, (_, want) in matrix(group).items()}
    files = {SPECS/g/(n+".cfg") for g, n in expected}
    require(len(expected) == 240 and files == set(SPECS.rglob("*.cfg")), "legacy TLC inventory changed")
    sources = {}
    rows = {}
    with path.open(encoding="utf8", newline="") as stream:
        reader = csv.reader(stream, delimiter="\t")
        require(next(reader, []) == "group configuration expected implementation test receipt".split(),
                "wrong protocol table schema")
        for group, name, want, anchor, suite, marker in reader:
            key = group, name
            require(key not in rows and expected.get(key) == want, f"duplicate or mismatched {key}")
            file, _, symbol = anchor.partition("#")
            require(re.fullmatch(r"cpp/src/\w+\.cpp", file) and symbol.strip() and marker.strip() and suite,
                    f"invalid binding for {key}")
            if file not in sources:
                sources[file] = (ROOT/file).read_text(encoding="utf8")
            require(symbol in sources[file], f"{anchor} no longer found for {key}")
            rows[key] = suite, marker
    require(rows.keys() == expected.keys(), f"missing protocol bindings {expected.keys()-rows.keys()}")
    return rows


def receipts(cases, evaluate):
    rows = bindings()
    native_expected()
    checks = set(rows.values()) | set(NATIVE.values()) | {("protocols", "immediate_ack")}
    for suite, marker in sorted(checks):
        result = evaluate(cases.get(suite), {"pass": [marker]})
        require(result["status"] == "passed", f"{suite} / {marker}: {result.get('reason')}")
    return dict(legacy=len(rows), native=len(NATIVE), receipts=len(checks),
                table=sha256(BINDINGS.read_bytes().replace(b"\r\n", b"\n")).hexdigest())


def verify_group(group, directory):
    report = json.loads((directory/"result.json").read_bytes())
    require(report["group"] == group and report["inputs"] == digest(group) and report["jar"] == JAR_SHA,
            f"wrong TLC inputs for {group}")
    remaining = matrix(group)
    counts = Counter()
    states = 0
    for row in report["cases"]:
        name = row["name"]
        require(name in remaining, f"unexpected or duplicate {group}/{name}")
        module, want = remaining.pop(name)
        require(row["ok"] is True and row["module"] == module and row["outcome"] == want
                and type(row["states"]) is int and row["states"] > 0, f"invalid result for {group}/{name}")
        states += row["states"]
        kind = "invariant" if want.startswith("violated:") and want != "violated:liveness" else want
        counts[kind] += 1
        log = (directory/(name+".log")).read_text(encoding="utf8", errors="replace")
        actions = re.findall(r"^State \d+: <(\w+)", log, re.M)
        numbers = re.findall(r"([\d,]+) distinct states found", log)
        require(outcome(log, row["exit"]) == want and (want == "ok" or actions)
                and actions == row["actions"] and numbers and int(numbers[-1].replace(",", "")) == row["states"],
                f"wrong trace for {group}/{name}")
    require(not remaining, f"missing configurations for {group}: {sorted(remaining)}")
    return dict(inputs=report["inputs"], cases=sum(counts.values()), counts=dict(counts), states=states)


def verify_models(delivery):
    bindings()
    native = json.loads((delivery/"tla-native/native.json").read_bytes())
    require(native["inputs"] == native_digest() and native["jar"] == JAR_SHA
            and native["cases"] == native_expected(), "missing or stale C++ models")
    proof = refinement.review(delivery/"tla-native", native["refinement"])
    groups = {g: verify_group(g, delivery/("tla-"+g)) for g in MODULES}
    counts = sum((Counter(row["counts"]) for row in groups.values()), Counter())
    return dict(groups=groups, models=native["cases"], refinement=proof, legacy=sum(counts.values()), counts=dict(counts),
                counterexamples=sum(counts.values())-counts["ok"], states=sum(r["states"] for r in groups.values()))
