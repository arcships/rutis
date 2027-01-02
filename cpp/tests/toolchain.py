"""Failure paths run inside a fresh FTLC reproduction, without touching the real cache."""
from contextlib import contextmanager
import os
from pathlib import Path
import shutil
import sys
import tempfile
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import ftlc_inputs as inputs
from reproduce_ftlc import fetch
sys.path.insert(0, str(inputs.HERE / 'resident'))
from build import prepare


@contextmanager
def rejects(reason):
    try:
        yield
    except SystemExit as exc:
        if reason not in str(exc):
            raise
    else:
        raise AssertionError(f"expected rejection: {reason}")


def test(root):
    cc = Path(os.environ["FTLC"])
    source = Path(os.environ["FTLC_SOURCE"])
    inputs.verify(cc, source)
    bad = root / "ftlc.exe"
    bad.write_bytes(b"not the pinned compiler")
    with rejects("SHA-256 mismatch for ftlc.exe"):
        prepare(bad, source, root)
    with patch.object(inputs, "PATCH", bad), rejects("SHA-256 mismatch"):
        inputs.verify(cc, source)
    with rejects("outside the upstream"):
        prepare(cc, source, source / "out")
    with rejects("Missing offline input"):
        fetch(root, "ftlc", True)
    bad.rename(root / ("ftlc-" + inputs.LOCK["downloads"]["ftlc"]["sha256"]))
    with rejects("SHA-256 mismatch"):
        fetch(root, "ftlc", True)
    clone = root / "upstream"
    shutil.copytree(source, clone)
    with rejects("SHA-256 mismatch for FTLC src"):
        with inputs.private_build(cc, clone, root / "out"):
            (clone / "src/unity.cpp").write_bytes(b"accidental edit")
    with rejects("SHA-256 mismatch for FTLC src"):
        prepare(cc, clone, root)
    # A truncated image must never count as a cache hit.
    stage = prepare(cc, source, root)
    assert prepare(cc, source, root) == stage
    (stage / "build/libimage_embed.cpp").write_bytes(b"")
    with rejects("Invalid FTLC stage"):
        prepare(cc, source, root)
    inputs.verify(cc, source)
    print("PASS missing/corrupt downloads, compiler, patch, private stage and upstream guards")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        test(Path(tmp))
