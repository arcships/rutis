"""Real protocol peer in the same Python process, over both embedding transports."""
import asyncio
import os
from pathlib import Path
from queue import Queue
import sys
import tempfile
import threading

ROOT = Path(__file__).resolve().parents[3]
os.environ["RUTIS_FFI_LIB"] = str(Path(sys.argv[1]).resolve())
sys.path.insert(0,str(ROOT/"python/rutis"))
from rutis.__main__ import Session
from rutis.host import Host, RutisFFIError

PLUGIN = '''
from rutis import define_plugin
from pathlib import Path
import os

def apply(ctx, cfg):
    class Counter:
        def read(self):
            return [cfg["n"], os.getpid()]
    ctx.provide("number", Counter())
    def release():
        with Path(__file__).with_suffix(".closed").open("a") as stream:
            print(cfg["n"], file=stream)
    ctx.effect(release)

plugin = define_plugin(apply, provides={"number":{"read":"sync"}},
    config={"type":"object","properties":{"n":{"type":"integer","default":19}}})
'''


class Transport:
    def __init__(self, channel):
        self.channel = channel

    def send(self, data):
        self.channel.send(data)

    def recv(self):
        return self.channel.recv()

    def close(self, reason):
        self.channel.close("done")


async def serve(channel):
    session = Session(Transport(channel), {"local":"ext", "expected":"embedded","declare":["runtime"]})
    session.start()
    await session.peer.closed
    await session.end()


def trial(directory, transport):
    name = "from_" + transport
    (directory / (name+".py")).write_text(PLUGIN)
    row = {"id":"counter", "name":name, "config":{"n":41}}
    spec = {"name":"ext", "anchor":str(directory), "npmDefault":True}
    with Host.start(config={"id":"embedded","rows":[row]}, local_runtime=spec, transport=transport) as host:
        def peer():
            try:
                asyncio.run(serve(host.local_channel))
            except BaseException as e:
                failures.put(e)
        failures = Queue()
        worker = threading.Thread(target=peer, daemon=True)
        worker.start()
        try:
            assert host.wait_ready(5000)["ready"]
            state = host.status()
            assert len(state["runtimes"]) == 1 and state["runtimes"][0]["name"] == "ext", state
            assert Path(state["runtimes"][0]["anchor"]) == directory
            def check_description(n):
                item, = host.entries("counter")["entries"]
                assert item["status"] == "active" and item["options"]["config"] == {"n": n}, item
                assert item["schema"]["properties"]["n"]["default"] == 19, item
                assert item["meta"]["source"] == "runtime",item
            check_description(41)
            assert host.call("number","read") == [41,os.getpid()]
            host.reconcile([dict(row,name="ext:"+name,config={"n":42})])
            assert host.call("number","read") == [42,os.getpid()]
            check_description(42)
            host.reconcile([])
            assert host.entries("counter") == {"entries":[]}
            try:
                host.call("number","read")
            except RutisFFIError as e:
                assert e.code == 3001
            else:
                raise AssertionError("withdrawn service still callable")
            host.reconcile([dict(row,config={"n":43})])
            check_description(43)
            assert host.call("number","read") == [43,os.getpid()]
        finally:
            report=host.shutdown(deadline_ms=3000)
            worker.join(8)
            if not failures.empty():
                raise failures.get()
            assert not worker.is_alive(),report
            assert report["clean"],report
        released=(directory/(name+".closed")).read_text().splitlines()
        assert released == ["41","42","43"], released
    print("PASS local",transport,"implicit and explicit routing, PID, update, removal and close",flush=True)


if __name__ == "__main__":
    if not __debug__:
        raise SystemExit("enable assertions")
    with tempfile.TemporaryDirectory(prefix="rutis local ") as base:
        directory=Path(base).resolve()
        sys.path.insert(0,str(directory))
        for transport in sys.argv[2:] or ("memory","shm"):
            trial(directory,transport)
