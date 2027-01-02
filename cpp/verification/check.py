"""Check the proved arithmetic against the header used by the C++ host and explore reloads."""
import argparse
from pathlib import Path
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
GENERATORS={"Handles.lean":"module_handles.hpp","Contracts.lean":"contracts.hpp"}


def check(lean, jar):
    for source,header in GENERATORS.items():
        generated = subprocess.check_output([lean, "--run", source], cwd=HERE, text=True, encoding="utf8")
        if generated != (HERE.parent/"src"/header).read_text(encoding="utf8"):
            raise SystemExit(f"{header} differs from {source}")
        print(f"PASS Lean {source} -> {header}", flush=True)
    for model in ("ModuleReload","GraphMigration"):
        with tempfile.TemporaryDirectory() as tmp:
            subprocess.run(["java", "-cp", jar.resolve(strict=True), "tlc2.TLC", "-workers", "1",
                            "-metadir", tmp, model], cwd=HERE, check=True)


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("jar", type=Path)
    parser.add_argument("--lean", default="lean")
    args=parser.parse_args()
    lean = str(Path(args.lean).resolve()) if Path(args.lean).is_file() else args.lean
    check(lean, args.jar)
