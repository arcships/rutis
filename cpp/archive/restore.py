"""Reconstruct the retired C++ source tree outside the active checkout."""
import argparse
import hashlib
from pathlib import Path, PurePosixPath
import tarfile
from tempfile import TemporaryDirectory

HERE = Path(__file__).resolve().parent
SUPPORT = HERE / "support.tar.xz"


def sources():
    expected = {}
    for record in (HERE/"original.sha256").read_text(encoding="ascii").splitlines():
        digest, name = record.split("  ",1)
        path = PurePosixPath(name)
        if (name in expected or path.is_absolute() or not path.parts or ".." in path.parts
                or path.as_posix() != name or "\\" in name or ":" in name):
            raise ValueError(f"invalid or duplicate archive path {name}")
        expected[name] = digest
    def checked(name, data):
        if expected.pop(name,None) != hashlib.sha256(data).hexdigest():
            raise ValueError(f"unexpected or modified source {name}")
        return name,data
    folder = HERE/"original"
    for path in sorted(folder.rglob("*")):
        if path.is_symlink():
            raise ValueError(f"unexpected link {path}")
        if path.is_file():
            yield checked(path.relative_to(folder).as_posix(),path.read_bytes().replace(b"\r\n",b"\n"))
    with tarfile.open(SUPPORT,"r|xz") as support:
        for item in support:
            if not item.isreg() or item.size > 2**20:
                raise ValueError(f"unexpected archive member {item.name}")
            yield checked(item.name,support.extractfile(item).read())
    if expected:
        raise ValueError(f"missing file {min(expected)}")


def restore(destination):
    if destination.exists() or destination.is_symlink():
        raise ValueError("choose a new path")
    target = destination.resolve()
    if target.is_relative_to(HERE.parent):
        raise ValueError("select a destination outside cpp")
    target.parent.mkdir(exist_ok=True,parents=True)
    with TemporaryDirectory(dir=target.parent) as tmp:
        stage = Path(tmp).resolve()/"snapshot"
        count = 0
        for name, data in sources():
            path = stage/"cpp"/name
            path.parent.mkdir(exist_ok=True,parents=True)
            with path.open("xb") as stream:
                stream.write(data)
            if name == "rutis":
                path.chmod(0o755)
            count += 1
        if target.exists() or target.is_symlink():
            raise ValueError("destination exists")
        stage.rename(target)
    print(f"verified {count} files")
    print("created historical source copy")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("destination",type=Path)
    try:
        restore(parser.parse_args().destination)
    except (ValueError,OSError,tarfile.TarError) as e:
        raise SystemExit(f"restore: {e}")
