"""The installed C++ library must satisfy the shared, generated contract."""
import ctypes
import json
import os
from pathlib import Path
import re
import sys
from threading import get_ident

root=Path(__file__).resolve().parents[3]
os.environ["RUTIS_FFI_LIB"]=str(Path(sys.argv[1]).resolve())
sys.path.insert(0,str(root/"python/rutis"))
from rutis.host import Host, AbortController, RutisFFIError, NativeChannel
from rutis._ffi import get_ffi

def coverage():
    abi=ctypes.CDLL(os.environ["RUTIS_FFI_LIB"])
    names=re.findall(r"\b(rutis_[a-z_]+)\(",(root/"crates/rutis-ffi/include/rutis_ffi.h").read_text())
    assert len(set(names))==33
    for name in names: assert getattr(abi,name)
    ffi=get_ffi()
    expected=json.loads((root/"crates/rutis-ops/manifest.json").read_text())
    catalog=ffi.manifest()
    assert catalog==expected and len(catalog["ops"])==22
    seen=set()
    original=ffi.call
    def call(handle,op,params=None,**kw):
        value=original(handle,op,params,**kw)
        seen.add(op)
        return value
    ffi.call=call
    ffi.call(0,"system.ping",{})
    a,b=NativeChannel.memory_pair()
    with a,b:
        a.send(b"abc")
        assert b.recv(timeout_ms=500)==b"abc"
    a,b=NativeChannel.shm_pair(65536)
    with a,b:
        b.send(b"shm")
        assert a.recv(timeout_ms=500)==b"shm"
    a,fds=NativeChannel.shm_create(65536)
    with a, NativeChannel.shm_attach(*fds.values()) as b:
        a.send(b"transfer")
        assert b.recv(timeout_ms=500)==b"transfer"
    cfg={"id":"app","rows":[]}
    with Host.start(config=cfg) as h, Host.start(config={"id":"other"}) as other:
        assert h.wait_ready(500)["ready"]
        assert h.check([])["ok"]
        h.reconcile(rows=[])
        h.edit("create",id="a",name="py:demo",disabled=True)
        assert h.entries("a")["entries"][0]["status"]=="disabled"
        assert h.reload(cfg)["rows"]==0
        assert not h.diagnostics()["shuttingDown"]
        for transport in ("memory","shm"):
            with h.open_channel(transport=transport) as ch:
                assert json.loads(ch.recv(timeout_ms=500))["endpoint"]=="app"
        caller=get_ident()
        def echo(method,data):
            assert get_ident()==caller
            assert any(s["name"]=="echo" for s in h.status()["services"])
            return b"handled "+data
        h.register_service("echo",echo,methods=["ping"])
        assert h.call("echo","ping",[7])=="handled 7"
        try: other.call("echo","ping",[1])
        except RutisFFIError as e: assert e.code==3001,e
        else: raise AssertionError("cross-host capability leaked")
        h.unregister_service("echo")
        with AbortController() as token:
            stream=h.watch(abort=token,raw_frames=True,timeout_ms=500)
            h.reconcile(rows=[])
            assert stream.next_frame()["type"]=="event"
            ffi.call(token.handle,"abort.cancel",{})
            assert stream.next_frame()=={"type":"end","outcome":"cancelled","seq":1}
            assert stream.next_frame() is None
            seen.add("host.watch")
        assert h.status()["rows"]==[]
        events=h.watch(services=True,raw_frames=True,timeout_ms=1000)
        assert h.shutdown()["clean"]
        assert events.next_frame()["outcome"]=="completed"
        assert other.status()["services"]
    item=ffi.call(0,"abort.create",{})["abort"]
    assert ffi.call(0,"handle.drop",{"target":item})["dropped"]
    assert not ffi.call(0,"handle.drop",{"target":item})["dropped"]
    assert seen=={x["name"] for x in catalog["ops"]},seen
    print("PASS 33 exports and 22 executed ops, callback affinity, reentrant status, isolation and terminal watch")

def observability():
    for mode in ("off", "metrics", "sampled"):
        doc = {"id": "telemetry", "observability": {"mode": mode, "source_map": False}}
        with Host.start(config=doc) as h:
            assert h.diagnostics()["observability"] is None
            token = h.on_sync("private-event", lambda arg: None)
            for _ in range(80):
                h.emit("private-event", b"sensitive-payload")
            h.off(token)
            h.emit("private-event", b"never-retained")
            data = h.diagnostics(include_observability=True)["observability"]
            snap = data["snapshot"]
            assert data["mode"] == snap["mode"] == mode
            assert snap["active_listeners"] == 0 and "sites" not in data
            assert data["samplesCount"] == len(snap["samples"]) == (64 if mode == "sampled" else 0)
            assert data["metricsCount"] == len(snap["rows"])
            assert "private-event" not in str(snap) and "sensitive" not in str(snap)
            if mode == "off":
                assert snap["rows"] == []
            else:
                for phase in ("Admission", "Selection", "Listener"):
                    assert sum(r["ok"] for r in snap["rows"] if r["phase"] == phase) == 80, data
            sites = h.diagnostics(include_observability=True, include_sites=True)["observability"]["sites"]
            assert not any(site["file"] for site in sites)
            assert h.shutdown()["clean"]
    print("PASS FFI snapshot boundaries, no payloads, listener off and bounded history")


if __name__ == "__main__":
    coverage()
    observability()
