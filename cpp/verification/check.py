"""Check the proved arithmetic against the header used by the C++ host and explore reloads."""
import argparse
from pathlib import Path
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
HEADER = HERE.parent/"src/module_handles.hpp"


def check(lean, jar):
    generated = subprocess.check_output([lean, "--run", "Handles.lean"], cwd=HERE, text=True, encoding="utf8")
    if generated != HEADER.read_text(encoding="utf8"):
        raise SystemExit("module_handles.hpp differs from Handles.lean")
    print("PASS Lean handle arithmetic and generated C++ header", flush=True)
    with tempfile.TemporaryDirectory() as tmp:
        subprocess.run(["java", "-cp", jar.resolve(strict=True), "tlc2.TLC", "-workers", "1",
                        "-metadir", tmp, "ModuleReload"], cwd=HERE, check=True)


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("jar", type=Path)
    parser.add_argument("--lean", default="lean")
    args=parser.parse_args()
    lean = str(Path(args.lean).resolve()) if Path(args.lean).is_file() else args.lean
    check(lean, args.jar)
