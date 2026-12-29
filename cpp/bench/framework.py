"""Compare two host trees with the same FTLC and unmodified SDK."""
import argparse
import json
from pathlib import Path
import statistics
import subprocess
import sys

import measure

CPP = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(CPP))
import build_ftlc


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--before", type=Path, required=True)
    cli.add_argument("--out", type=Path, required=True)
    cli.add_argument("--runs", type=int, default=5)
    cli.add_argument("--soak", action="store_true", help="also check 20 refreshes and 100 config edits")
    args = cli.parse_args()
    args.out.parent.mkdir(exist_ok=True, parents=True)
    cc = build_ftlc.compiler()
    results, drivers = {}, {}
    for name, tree in [("before", args.before.resolve()), ("after", CPP)]:
        exe = args.out.resolve().parent / ("driver-" + name + build_ftlc.SUFFIX)
        subprocess.run(build_ftlc.command(cc, tree, exe, CPP / "bench/driver.cpp", "-O0", 4), check=True)
        drivers[name] = exe
        results[name] = {"core": [], "host": []}

    for i in range(args.runs):
        for name in list(drivers)[::1 if i % 2 == 0 else -1]:
            data = results[name]
            data["core"].append(measure.core(drivers[name]))
            row = measure.host(drivers[name], CPP.parent)
            if not row["retained"] or not row["check_isolated"]:
                raise RuntimeError(row)
            data["host"].append(row)
            args.out.write_text(json.dumps(results, indent=2))
    if args.soak:
        result = measure.host(drivers["after"], CPP.parent, soak=True)
        series = result["series"]
        assert len(series) == 20 and all(item["children"] == 2 for item in series)
        results["after"]["soak"] = result
        args.out.write_text(json.dumps(results, indent=2))
    for name, data in results.items():
        print(name)
        for kind in ["core", "host"]:
            for field in ["ms", "tree_mib", "root_mib", "peak_mib", "resources"]:
                rows = [sample[field] for sample in data[kind] if field in sample]
                if not rows:
                    continue
                print(kind, field, {key: round(statistics.median(
                    statistics.median(row[key]) if isinstance(row[key], list) else row[key]
                    for row in rows), 6) for key in rows[0] if row_numeric(rows[0][key])})


def row_numeric(value):
    return isinstance(value, (float, int)) or (isinstance(value, list) and value and isinstance(value[0], (float, int)))


if __name__ == "__main__":
    main()
