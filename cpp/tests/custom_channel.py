"""Connect two hosts via two original Go TCP relay plugins and a byte pipe."""
from contextlib import contextmanager
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
from threading import Thread
from remote import PY,ROOT,ENV,PROVIDER,CLIENT,project,running,service,until,request,call

@contextmanager
def pipes():
    with socket.socket() as listener:
        listener.bind(("127.0.0.1",0))
        listener.listen()
        listener.settimeout(15)
        peers=[]
        def forward(src,dest):
            try:
                while True:
                    chunk=src.recv(65536)
                    if not chunk: break
                    dest.sendall(chunk)
            except OSError: pass
            try: dest.shutdown(socket.SHUT_WR)
            except OSError: pass
        def bridge():
            try:
                for _ in (0,1):
                    conn=listener.accept()[0]
                    conn.settimeout(25)
                    peers.append(conn)
            except OSError: return
            a,b=peers
            other=Thread(target=forward,args=(a,b))
            other.start()
            forward(b,a)
            other.join(10)
        thread=Thread(target=bridge)
        thread.start()
        try: yield "127.0.0.1:"+str(listener.getsockname()[1]),peers
        finally:
            listener.close()
            for client in peers: client.close()
            thread.join(timeout=20)
            assert not thread.is_alive()

def main(w):
    binary=w/("relay.exe" if os.name=="nt" else "relay")
    cfg={"runtimes":{**PY,"go":{"binaries":[str(binary)]}}}
    subprocess.run(["go","build","-o",binary,"./cmd/multilang"],cwd=ROOT/"crates/rutis-loader/tests/fixtures/go",
                   env=dict(ENV,GOWORK="off"),check=True,timeout=150)
    a,b=project(w,"office"),project(w,"main")
    with pipes() as (address,peers):
        route={"id":"cable","name":"go:tcp_relay","config":{"address":address}}
        home={"id":"office",**cfg,"rows":[PROVIDER,route]}
        foreign={"id":"foreign","name":"cable:py:extra","config":{"n":17}}
        work={"id":"main",**cfg,"rows":[foreign,CLIENT,route]}
        with running(a,home) as (left,state):
            assert state["services"]["rutis/sessions"]=="host" and state["rows"]["cable"]["state"]=="running",state
            with running(b,work) as (right,state):
                assert state["rows"]["cable"]["state"]=="running",state
                service(right,"reader")
                assert call(right,"reader.now")==42
                assert call(right,"reader.event")==42
                assert call(right,"reader.waterfall")=="clock(ok)"
                failed=until(right,lambda s:s["rows"]["foreign"]["state"]=="failed")
                assert "clock" in failed["rows"]["foreign"]["error"] and "inject" in failed["rows"]["foreign"]["error"]
                assert "echo" not in failed["services"] and call(right,"reader.now")==42
                foreign["inject"]=["clock"]
                (b/"rutis.json").write_text(json.dumps(work))
                request(right,"reload")
                assert service(right,"echo")["services"]["echo"]=="foreign"
                assert call(right,"echo.number")==17
                assert request(right,"inspect")["resources"]["channels"]==1
                peers[0].shutdown(socket.SHUT_WR)
                until(left,lambda s:not s["connections"]["cable"]["peers"])
                until(right,lambda s:"reader" not in s["services"] and "echo" not in s["services"])
                for p,w in [(left,a),(right,b)]:
                    (w/"rutis.json").write_text(json.dumps({"rows":[],"id":w.name}))
                    request(p,"reload")
                    for _ in range(5): request(p,"status")
                    res=request(p,"inspect")["resources"]
                    assert not any(res[k] for k in ("channels","links","sessions","references","held_references","leases")),res
    print("PASS rutis/sessions original Go TCP relay, two hosts, remote row, calls, events, callback, half-close and unload")

if __name__=="__main__":
    with tempfile.TemporaryDirectory(prefix="rutis message ") as d: main(Path(d))
