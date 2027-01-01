"""External clients never share the host's stdio, cwd or native objects."""
import concurrent.futures as futures
from contextlib import contextmanager
import json
import os
from pathlib import Path
import subprocess as sp
import sys
import tempfile
import time

from host import ENV, HOST, receive, request

PLUGIN = """
import asyncio, os
from pathlib import Path
from rutis import define_plugin

def apply(ctx, config):
    with open("started", "a") as f: print(os.getpid(), file=f)
    class Counter:
        n=0
        def inc(self, delta=1):
            self.n += delta
            return self.n
        def echo(self, value): return "x"*70000 if value=="big" else value
        def fail(self): raise ValueError("counter failed")
        async def wait(self, reason):
            Path(reason).touch()
            try: await asyncio.sleep(30)
            finally: Path(reason+".done").touch()
    ctx.provide("state.counter", Counter())
    ctx.effect(lambda: Path("stopped").touch())
plugin = define_plugin(apply, provides={"state.counter": {
    "inc":"sync", "echo":"sync", "fail":"sync", "wait":"async"}})
"""


def until(test, deadline=12):
    end=time.monotonic()+deadline
    while time.monotonic()<end:
        if test(): return
        time.sleep(.03)
    raise AssertionError("timeout waiting for "+str(test))


def query(*args, ok=True):
    result=sp.run([HOST,*args,"--json"],env=ENV,stdin=sp.DEVNULL,capture_output=True,
                  timeout=25,text=True,encoding="utf-8")
    assert result.returncode==(0 if ok else 1), (result,args)
    value=json.loads(result.stdout)
    return value if ok else value["error"]


def call(work,method,*args,ok=True):
    return query("call","--config",work,"state.counter."+method,*args,ok=ok)


def save(file):
    file.parent.mkdir(parents=True,exist_ok=True)
    (file.parent/"counter.py").write_text(PLUGIN)
    file.write_text(json.dumps({"runtimes":{"py":{"python":sys.executable}},
                                "rows":[{"id":"counter","name":"py:counter"}]}))


@contextmanager
def live(file,mode="run"):
    p=sp.Popen([HOST,mode,file,"--stdio","--wait-ready","--watch-config"],env=ENV,
               stdin=sp.PIPE,stdout=sp.PIPE,text=True,encoding="utf-8")
    try:
        state=receive(p)
        assert state["ok"],state
        yield p
    finally:
        if p.poll() is None:
            try:
                request(p,"shutdown")
                assert p.wait(15)==0
            finally:
                if p.poll() is None: p.kill()
        p.wait()
        p.stdin.close()
        p.stdout.close()


def control_name(file,pid):
    h=14695981039346656037
    key=file.resolve().as_posix()
    if os.name=="nt": key=key.lower()
    for c in key.encode():
        h=((h^c)*1099511628211)%(1<<64)
    return str(h)+"-"+str(pid)


def privacy(file,pid):
    name=control_name(file,pid)
    if os.name!="nt":
        item=Path(ENV["XDG_RUNTIME_DIR"])/f"rutis-{os.geteuid()}"/name
        assert item.is_socket() and item.stat().st_mode&0o777==0o600,item
        assert item.parent.stat().st_mode&0o777==0o700
        return
    # Inspect the actual kernel object's DACL, not the creation template.
    import ctypes as c
    kernel=c.WinDLL("kernel32",use_last_error=True)
    sec=c.WinDLL("advapi32",use_last_error=True)
    kernel.FindFirstFileA.restype=c.c_void_p
    data=c.create_string_buffer(512)
    found=kernel.FindFirstFileA(br"\\.\pipe\rutis-*-"+name.encode(),data)
    assert found!=c.c_void_p(-1).value,(name,c.get_last_error())
    kernel.FindClose(c.c_void_p(found))
    path=br"\\.\pipe\\"[:-1]+data[44:].split(b"\0")[0]
    kernel.CreateFileA.restype=c.c_void_p
    handle=c.c_void_p(kernel.CreateFileA(path,0x20000,0,None,3,0x110000,None))
    assert handle.value!=c.c_void_p(-1).value,(path,c.get_last_error())
    try:
        owner,acl,desc=(c.c_void_p() for _ in range(3))
        assert not sec.GetSecurityInfo(handle,6,5,c.byref(owner),None,c.byref(acl),None,c.byref(desc))
        try:
            assert acl and c.c_ushort.from_address(acl.value+4).value==1
            ace=c.c_void_p()
            assert sec.GetAce(acl,0,c.byref(ace))
            assert c.c_byte.from_address(ace.value).value==0
            assert sec.EqualSid(owner,c.c_void_p(ace.value+8))
        finally: kernel.LocalFree(desc)
    finally: kernel.CloseHandle(handle)


def test(root):
    work=root/"one"/"app"
    file=work/"rutis.json"
    save(file)
    assert "no running host" in query("status",file,ok=False)
    assert "no running host" in call(work,"inc",ok=False)
    assert not (work/"started").exists()
    with live(work) as parent:
        status=query("status",file)
        assert status["host_pid"]==parent.pid and status["mode"]=="run"
        assert "state.counter" in status["services"] and status["rows"]["counter"]["state"]=="running",status
        for key in ("instances","connections","listeners","runtimes"): assert key in status
        privacy(file,parent.pid)
        assert call(work,"inc")==1
        assert call(file,"inc","2")==3
        assert call(work,"echo",'["hello",7]')==["hello",7]
        assert "counter failed" in call(work,"fail",ok=False)
        assert "method" in call(work,"unknown",ok=False)
        assert "no running host" in query("status",file,"--pid",str(os.getpid()),ok=False)
        count=8
        with futures.ThreadPoolExecutor(count) as pool:
            values=list(pool.map(lambda _:call(work,"inc"),range(count)))
        assert sorted(values)==list(range(4,4+count)),values
        assert call(work,"echo",json.dumps("big"))=="x"*70000
        assert status["runtimes"]==query("status",work)["runtimes"]
        assert (work/"started").read_text().splitlines()==[str(status["runtimes"]["py"])]
        other=root/"two"/"app"/"rutis.dev.json"
        save(other)
        with live(other.parent,"dev") as second:
            assert query("status",other.parent)["host_pid"]==second.pid
            assert call(other.parent,"inc")==1 and call(work,"inc")==4+count
        with live(file,"dev") as other_host:
            error=query("status",work,ok=False)
            assert all(part in error for part in ("multiple",str(other_host.pid),str(parent.pid))),error
            assert query("status",file,"--pid",str(parent.pid))["host_pid"]==parent.pid
            assert query("call","--config",work,"--pid",str(other_host.pid),"state.counter.inc")==1
        before=query("status",work)
        for label in ("timeout","disconnected"):
            opts=["--timeout","0.8"] if label=="timeout" else []
            q=sp.Popen([HOST,"call","--config",work,"state.counter.wait",json.dumps(label),"--json",*opts],
                       stdin=sp.DEVNULL,stdout=sp.PIPE,env=ENV,text=True)
            try:
                until((work/label).exists)
                assert query("status",work)["host_pid"]==parent.pid
                if label=="timeout":
                    stdout,_=q.communicate(timeout=8)
                    assert q.returncode==1 and "outcome unknown" in json.loads(stdout)["error"],stdout
                else:
                    q.kill()
                    q.wait()
                until((work/(label+".done")).exists)
                assert request(parent,"inspect")["resources"]["core"]["calls"]==0
            finally:
                if q.poll() is None: q.kill()
                q.wait()
                q.stdout.close()
        stream=sp.Popen([HOST,"watch",work,"--json"],env=ENV,stdout=sp.PIPE,stdin=sp.DEVNULL,text=True)
        try:
            assert json.loads(stream.stdout.readline())==before
            prev=file.read_text()
            file.write_text("{")
            failed=json.loads(stream.stdout.readline())
            assert failed["last_reload"]["retained"] and failed["rows"]==before["rows"],failed
            assert call(work,"inc")==5+count
            file.write_text(prev)
            assert "last_reload" not in json.loads(stream.stdout.readline())
            assert query("status",file)["runtimes"]==status["runtimes"]
            request(parent,"shutdown")
            assert parent.wait(20)==0
            assert stream.wait(10)==1 and "closed" in json.loads(stream.stdout.readline())["error"]
        finally:
            if stream.poll() is None: stream.kill()
            stream.wait()
            stream.stdout.close()
    assert "no running host" in query("status",file,ok=False)
    with live(file) as victim:
        assert call(work,"inc")==1
        victim.kill()
        victim.wait()
    assert ("no running" if os.name=="nt" else "stale") in query("status",file,ok=False)
    with live(file) as current:
        assert query("status",file)["host_pid"]==current.pid
        assert call(file,"inc")==1
    if os.name!="nt":
        folder=Path(ENV["XDG_RUNTIME_DIR"])/f"rutis-{os.geteuid()}"
        assert not list(folder.iterdir())
        folder.chmod(0o755)
        assert "unsafe" in query("status",file,ok=False)
        folder.chmod(0o700)
        folder.rmdir()
        folder.symlink_to(root,target_is_directory=True)
        assert "unsafe" in query("status",file,ok=False)
        folder.unlink()
    print("PASS local control: same PID/state, two projects, concurrent requests, private access, cancellation, watch, recovery")


if __name__=="__main__":
    with tempfile.TemporaryDirectory(prefix="rutis ctl ") as directory:
        if os.name!="nt":
            # Force a path longer than sun_path even with /tmp as the root.
            long_dir=Path(directory)/("x"*96)
            long_dir.mkdir(mode=0o700)
        ENV["XDG_RUNTIME_DIR"]=str(long_dir) if os.name!="nt" else directory
        test(Path(directory))
