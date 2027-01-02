"""Integrity checks shared by the private Windows FTLC builds."""
from contextlib import contextmanager
import hashlib
import json
from pathlib import Path

HERE = Path(__file__).resolve().parent
LOCK = json.loads((HERE / "ftlc.lock.json").read_bytes())
PATCH = HERE / "resident" / ("ftlc-" + LOCK["version"] + ".patch")


def digest(path):
    result = hashlib.sha256()
    with Path(path).open("rb") as f:
        for block in iter(lambda: f.read(1024 * 1024), b""):
            result.update(block)
    return result.hexdigest()


def check(actual, expected, name):
    if actual != expected:
        raise SystemExit(f"SHA-256 mismatch for {name}: expected {expected}, got {actual}")


def tree_digest(root, paths):
    result = hashlib.sha256()
    for path in sorted(paths, key=lambda p: p.relative_to(root).as_posix()):
        if path.is_symlink() or getattr(path, "is_junction", lambda: False)():
            raise SystemExit(f"unexpected link in FTLC inputs: {path}")
        if path.is_file():
            name = path.relative_to(root).as_posix()
            result.update(f"{digest(path)}  {name}\n".encode())
    return result.hexdigest()


def verify(cc, source):
    check(digest(cc), LOCK["downloads"]["ftlc"]["sha256"], "ftlc.exe")
    check(digest(PATCH), LOCK["patch_sha256"], PATCH.name)
    paths = [source / "LICENSE", source / "src", *(source / "src").rglob("*")]
    check(tree_digest(source, paths), LOCK["source_sha256"], "FTLC src + LICENSE")


@contextmanager
def private_build(cc, source, out):
    if out.resolve().is_relative_to(source.resolve()):
        raise SystemExit("FTLC output must be outside the upstream source tree")
    verify(cc, source)
    try:
        yield
    finally:
        verify(cc, source)
