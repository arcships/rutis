"""One local app, one writer and a vote from every running CLI host.

Only the rename of new/rutis.lock commits. Nothing removes the old package
tree before that point. See src/upgrade.hpp for the host half of the protocol.
"""
from contextlib import contextmanager
import errno
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time

from . import languages
from .packages import Error, MANIFEST, plain, sources, tree

LOCK = "rutis.lock"
CONFIG = "rutis.json"
MANAGED = ".rutis"
JOURNAL = ".rutis-upgrade"
HOSTS = ".rutis-stage-hosts"
PATHS = (MANAGED, MANIFEST, CONFIG)
TIMEOUT = 45


@contextmanager
def lease(path):
    # One byte, also locked by rutis-host. Never unlink the writer lock:
    # another process could otherwise obtain a lock on a different inode.
    with plain(path).open("a+b") as handle:
        try:
            if os.name == "nt":
                import msvcrt
                handle.seek(0)
                msvcrt.locking(handle.fileno(), msvcrt.LK_NBLCK, 1)
            else:
                import fcntl
                fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError as exc:
            if exc.errno not in (errno.EACCES, errno.EAGAIN, errno.EDEADLK):
                raise
            yield False
        else:
            yield True


def alive(root, name):
    if not re.fullmatch("[0-9a-f]{16}", name):
        raise Error("invalid upgrade participant")
    path = plain(root/HOSTS)/name
    if not plain(path).exists():
        return False
    try:
        with lease(path) as acquired:
            return not acquired
    except FileNotFoundError:
        return False


def hosts(root):
    directory = plain(root/HOSTS)
    if directory.is_dir():
        for path in directory.iterdir():
            if alive(root, path.name):
                yield path.name
            else:
                path.unlink(missing_ok=True)


def wait_for(root, phase, timeout=TIMEOUT):
    votes = plain(root/JOURNAL/"votes")
    pending = list(votes.iterdir())
    deadline = time.monotonic() + timeout
    while pending:
        for vote in pending[:]:
            plain(vote)
            if phase != "done" and plain(vote/"error").is_file():
                raise Error((vote/"error").read_text(encoding="utf8", errors="replace").strip())
            if not alive(root, vote.name):
                if phase != "done":
                    raise Error("host exited during upgrade")
            elif not (vote/phase).exists():
                if time.monotonic() >= deadline:
                    raise Error(f"host timeout waiting for {phase}")
                continue
            pending.remove(vote)
        if pending:
            time.sleep(.02)


def move(src, dst, *, create=False):
    # Windows scanners can briefly hold a new project directory open.
    # Never turn a failed creation into replacement of a concurrent project.
    until = time.monotonic() + 2
    delay = .025
    while True:
        try:
            if create:
                if dst.exists() or dst.is_symlink():
                    raise Error(f"destination already exists: {dst}")
                src.rename(dst)
            else:
                src.replace(dst)
            return
        except PermissionError as exc:
            if getattr(exc, "winerror", None) not in (5, 32, 33) or time.monotonic() >= until:
                raise
            time.sleep(delay)
            delay = min(delay*2, .2)


def restore(root):
    journal = plain(root/JOURNAL)
    if not journal.exists():
        return
    if not plain(journal/"v1").is_file():
        raise Error("refusing to modify unrecognized .rutis-upgrade")
    new, old = plain(journal/"new"), plain(journal/"old")
    if not (new.is_dir() and old.is_dir() and plain(journal/"votes").is_dir()):
        raise Error("invalid upgrade journal, backups preserved")
    committed = not plain(new/LOCK).exists()
    if not committed:
        (journal/"abort").touch()
        # Repeatable even if killed between the two renames. Never remove
        # the last good copy when a Windows sharing violation blocks rollback.
        for key in reversed(PATHS):
            saved, staged, live = plain(old/key), plain(new/key), plain(root/key)
            if saved.exists():
                if live.exists():
                    if staged.exists():
                        raise Error(f"conflicting files during recovery: {key}")
                    move(live, staged)
                move(saved, live)
        (journal/"restored").touch()
    wait_for(root, "done", timeout=5)
    # A kill during garbage collection must leave no apparent transaction.
    with tempfile.TemporaryDirectory(prefix=".rutis-stage-", dir=root) as tmp:
        move(journal, Path(tmp)/"finished")
    return committed


class EditBusy(Error):
    pass


@contextmanager
def editing(root):
    with lease(root/".rutis-edit") as acquired:
        if not acquired:
            raise EditBusy("project edit in progress, retry after it finishes")
        try:
            restore(root)
        except (Error, OSError) as exc:
            raise Error(f"upgrade recovery pending: {exc}. Release busy files and run rutis verify") from exc
        yield


def write_payload(root, payload, previous=None):
    for name, data in payload.items():
        p = root/name
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(data)
        if languages.is_program(name):
            p.chmod(0o755)
        if previous is not None:
            prev = previous/name
            if prev.is_file() and prev.read_bytes() == data:
                stat = prev.stat()
                os.utime(p, ns=(stat.st_atime_ns, stat.st_mtime_ns))


def probe(project, candidate, tmp):
    # Run trusted plugin startup in a disposable tree. Do not let the probe
    # modify the bytes about to be installed, or execute an install script.
    from .delivery import run
    shutil.copytree(candidate, tmp)
    write_payload(tmp, sources(project.root, project.meta))
    try:
        proc = run(tmp, "run", "--stdio", "--wait-ready", timeout=60, input=b'{"op":"shutdown"}\n',
                   stdout=subprocess.PIPE, stderr=subprocess.PIPE, check_exit=False)
    except subprocess.TimeoutExpired as exc:
        raise Error("cold startup timed out") from exc
    replies = [json.loads(line[7:]) for line in proc.stdout.splitlines() if line.startswith(b"rutis> ")]
    if proc.returncode or len(replies) != 2 or not all(r["ok"] for r in replies):
        why = proc.stderr.decode("utf8", "replace").strip()[-2000:]
        raise Error("cold startup failed: " + (why or str(proc.returncode)))
    for name, row in replies[0]["value"]["rows"].items():
        if row["state"] != "running":
            raise Error(f"cold startup failed: {name}: {row['state']} {row.get('error', '')}")


def versions(before, after):
    def label(p):
        return p["version"] if p else "absent"
    return ", ".join(f"{key}@{label(before.get(key))} -> {key}@{label(after.get(key))}"
                     for key in sorted(set(before) | set(after)) if before.get(key) != after.get(key))


def upgrade(project, files, installed, records, marker, *, verify=True, baseline=None):
    root = project.root
    journal = root/JOURNAL
    report = versions(project.pins, records)
    try:
        if plain(root/MANAGED/"managed").read_bytes() != marker:
            raise Error("refusing to replace unmanaged .rutis directory")
        # Verify against the pre-edit lock even for 'add name@new-version'.
        from .packages import digest
        current = plain(root/MANAGED)
        def fingerprint():
            return digest({p.relative_to(current).as_posix():p.read_bytes() for p in tree(current)})
        expected=baseline or project.old["tree"]
        if fingerprint()!=expected:
            raise Error("installed files changed, run install --frozen before upgrading")
        with tempfile.TemporaryDirectory(prefix=".rutis-stage-", dir=root) as tmp:
            tx = Path(tmp)/"transaction"
            new = tx/"new"
            (tx/"old").mkdir(parents=True)
            (tx/"votes").mkdir()
            (tx/"v1").touch()
            write_payload(new/MANAGED, installed, current)
            original = project.original
            write_payload(new, {**original, **files})
            if verify: probe(project, new, Path(tmp)/"probe")
            for name in hosts(root):
                (tx/"votes"/name).mkdir()
            move(tx, journal)
        wait_for(root, "paused")
        if any((root/n).read_bytes()!=data for n,data in original.items()) or fingerprint()!=expected:
            raise Error("project changed during upgrade")
        for key in PATHS:
            if key == MANAGED or key in files:
                move(root/key, journal/"old"/key)
                move(journal/"new"/key, root/key)
        (journal/"trial").touch()
        wait_for(root, "ready")
        # All hosts are parked inside Core's before_commit. A failed replace
        # still leaves new/rutis.lock in place, so every vote is revoked.
        move(journal/"new"/LOCK, root/LOCK)
    except (Exception, KeyboardInterrupt) as exc:
        try:
            decided = restore(root)
        except (Error, OSError) as recovery:
            raise Error(f"RollbackFailed ({report}): {exc}. Recovery pending: {recovery}. Release busy files and run rutis verify") from recovery
        if not decided:
            raise Error(f"ApplyFailed: upgrade rejected ({report}): {exc}. Previous version retained. Run rutis verify") from exc
    try:
        restore(root)
    except (Error, OSError) as exc:
        print(f"rutis: upgrade committed ({report}), cleanup pending: {exc}. Run rutis verify", file=sys.stderr)
