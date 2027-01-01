"""Deadline, cancellation and watch races on the real embedded process path."""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import sys
import tempfile
import time

from matrix import alive

root = Path(__file__).resolve().parents[3]
os.environ["RUTIS_FFI_LIB"] = str(Path(sys.argv[1]).resolve())
os.environ["RUTIS_PYTHON_PATH"] = str(root / "python/rutis")
sys.path.insert(0, os.environ["RUTIS_PYTHON_PATH"])
from rutis.host import AbortController, Host, RutisFFIError

PLUGIN = """
import asyncio
from pathlib import Path
from rutis import define_plugin

def apply(ctx, cfg):
    class Task:
        async def wait(self, label, seconds):
            Path(label).touch()
            try:
                await asyncio.sleep(seconds)
                return label
            finally:
                Path(label+'.done').touch()
        def alive(self): return 42
    ctx.provide('task', Task())
    async def retire():
        Path('retire').touch()
        await asyncio.sleep(cfg.get('delay', 0))
    ctx.effect(retire)

plugin = define_plugin(apply, provides={'task': {'wait': 'async', 'alive': 'sync'}})
"""


def until(condition):
    end = time.monotonic() + 5
    while not condition():
        if time.monotonic() > end:
            raise AssertionError("condition timed out")
        time.sleep(.01)


def cycle(work, stuck):
    (work / "service.py").write_text(PLUGIN)
    doc = {"id": "owner", "runtimes": {"py": {"python": sys.executable}}, "rows": [
        {"id": "task", "name": "py:service", "config": {"delay": 30 if stuck else 0}}]}
    path = work / "rutis.json"
    path.write_text(json.dumps(doc))
    with Host.start(config_path=path) as host, ThreadPoolExecutor(3) as pool:
        pid = host.status()["runtimes"][0]["pid"]
        assert alive(pid)
        if not stuck:
            assert host.call("task", "wait", ["long", 1.1]) == "long"
            with AbortController() as token:
                future = pool.submit(host.call, "task", "wait", ["cancel", .6], abort=token)
                until((work / "cancel").exists)
                token.cancel()
                try:
                    future.result(3)
                except RutisFFIError as exc:
                    assert exc.code == 1005, exc
                else:
                    raise AssertionError("in-flight cancellation ignored")
                assert host.call("task", "alive") == 42
                until((work / "cancel.done").exists)
                assert host.call("task", "wait", ["next", .01]) == "next"
            with AbortController() as token:
                watch = host.watch(raw_frames=True, timeout_ms=2000, abort=token)
                waiting = pool.submit(watch.next_frame)
                token.cancel()
                assert waiting.result(3)["outcome"] == "cancelled"
                assert watch.next_frame() is None
            overflow = host.watch(raw_frames=True, timeout_ms=1000, loader=False, services=True)
            for _ in range(132):
                host.register_service("flip", lambda *_: b"", methods=["take"])
                host.unregister_service("flip")
            records = list(overflow)
            assert len(records) == 257 and records[-1]["outcome"] == "errored"
        active = host.watch(raw_frames=True, timeout_ms=5000)
        waiter = pool.submit(active.next_frame)
        start = time.monotonic()
        report = host.shutdown(deadline_ms=150 if stuck else 3000, kill_processes=True)
        elapsed = time.monotonic() - start
        assert waiter.result(2)["outcome"] == "completed"
        assert active.next_frame() is None
        assert report["clean"] == (not stuck), report
        if stuck:
            assert elapsed < 1.5 and report["unfinished"], (report, elapsed)
            assert "task" in report["unfinished"], report
        assert (work / "retire").exists(), report
        until(lambda: not alive(pid))
        print("shutdown", stuck, report)


if __name__ == "__main__":
    for slow in (True, False):
        with tempfile.TemporaryDirectory(prefix="rutis lifecycle ") as temp:
            cycle(Path(temp), slow)
