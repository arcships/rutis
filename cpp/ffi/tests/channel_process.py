"""Handoff uses an explicit descriptor allowlist. No named shared resource."""
import os
from pathlib import Path
import subprocess
import sys

os.environ["RUTIS_FFI_LIB"]=str(Path(sys.argv[1]).resolve())
sys.path.insert(0,str(Path(__file__).resolve().parents[3]/"python/rutis"))
from rutis.host import NativeChannel, RutisFFIError

def message(i):
    return bytes([i%256])*(i*47%913)+b"\x00A"

def child():
    with NativeChannel.shm_attach(*map(int,sys.argv[2:])) as peer:
        peer.send(b"attached")
        for i in range(200):
            assert peer.recv(timeout_ms=2500)==message(i)
            peer.send(message(i)[::-1])
        assert peer.recv(timeout_ms=3000) is None

def transfer():
    local,peer=NativeChannel.shm_create(1024)
    handles=list(peer.values())
    opts={}
    if os.name=="nt":
        import _winapi
        startup=subprocess.STARTUPINFO()
        startup.lpAttributeList={"handle_list":handles}
        for fd in handles: os.set_handle_inheritable(fd,True)
        opts["startupinfo"]=startup
    else:
        opts["pass_fds"]=handles
    with local:
        try:
            p=subprocess.Popen([sys.executable,"-B",__file__,sys.argv[1],*map(str,handles)],**opts)
        finally:
            for fd in handles:
                if os.name=="nt": _winapi.CloseHandle(fd)
                else: os.close(fd)
        try:
            # Separate interpreter startup from delivery deadlines, including on emulated CPUs.
            assert local.recv(timeout_ms=30000)==b"attached"
            for i in range(200):
                local.send(message(i))
                assert local.recv(timeout_ms=3000)==message(i)[::-1]
            local.close("done")
            assert p.wait(timeout=8)==0
        finally:
            if p.poll() is None:
                p.kill()
                p.wait()

def wrap():
    for _ in range(50):
        a,b=NativeChannel.shm_pair(1024)
        with a,b:
            assert b.try_recv_batch()==[]
            a.send_batch([b"",b"123",b"45"])
            assert b.recv_batch(timeout_ms=100)==[b"",b"123",b"45"]
            a.send(b"1234")
            try: b.recv_into(bytearray(1),timeout_ms=100)
            except RutisFFIError as e: assert e.code==3006 and e.details["needed"]==4
            else: raise AssertionError("short read succeeded")
            assert b.recv(timeout_ms=100)==b"1234"
            a.close("rejected","out-of-date")
            try: b.recv(timeout_ms=100)
            except RutisFFIError as e: assert e.code==4002 and "out-of-date" in str(e)
            else: raise AssertionError("rejection lost")

if __name__=="__main__":
    if len(sys.argv)>2: child()
    else:
        transfer()
        wrap()
        print("PASS two processes, transferred handles, 200 ring wraps, 50 close cycles, batching, retry and rejection")
