"""Actual process groups and console controls. Only signal a private test console."""
from contextlib import contextmanager
import json
import os
from pathlib import Path
import signal
import subprocess as sp
import sys
import tempfile
import time
from host import ENV, HOST, receive, request

PLUGIN="""
import asyncio, os
from pathlib import Path
from rutis import define_plugin

def apply(ctx, config):
    class Probe:
        def pid(self): return os.getpid()
    ctx.provide("probe", Probe())
    async def cleanup():
        with open("cleanup","a") as f: print(os.getpid(),file=f)
        await asyncio.sleep(config)
        Path("finished").touch()
    ctx.effect(cleanup)
plugin=define_plugin(apply, provides={"probe":{"pid":"sync"}})
"""


class Process:
    """Retain a reference to this PID, surviving exit and possible reuse."""
    def __init__(self, pid):
        self.pid=pid
        self.handle=None
        if os.name=="nt":
            import ctypes as c
            self.k=c.WinDLL("kernel32",use_last_error=True)
            self.k.OpenProcess.restype=c.c_void_p
            self.handle=c.c_void_p(self.k.OpenProcess(0x101000,False,pid))
            assert self.handle.value
            assert self.k.WaitForSingleObject(self.handle,0)==258
        elif hasattr(os,"pidfd_open"):
            self.handle=os.pidfd_open(pid)
        else:
            os.kill(pid,0)

    def __enter__(self): return self

    def __exit__(self,*args):
        if os.name=="nt": self.k.CloseHandle(self.handle)
        elif self.handle is not None: os.close(self.handle)

    def exited(self,timeout=6):
        if os.name=="nt":
            return self.k.WaitForSingleObject(self.handle,int(timeout*1000))==0
        if self.handle is not None:
            import select
            return bool(select.select([self.handle],[],[],timeout)[0])
        end=time.monotonic()+timeout
        while True:
            try: os.kill(self.pid,0)
            except ProcessLookupError: return True
            if time.monotonic()>=end: return False
            time.sleep(.01)

    def ended(self):
        import ctypes as c
        assert self.exited()
        values=[c.c_ulonglong() for _ in range(4)]
        assert self.k.GetProcessTimes(self.handle,*(c.byref(v) for v in values))
        assert values[1].value
        return values[1].value


def trigger(pid,kind,owned=()):
    # Run the console sender in its own helper. Neither detach the test driver
    # nor address the user's terminal. Confirm every attached PID before use.
    import ctypes as c
    k=c.WinDLL("kernel32",use_last_error=True)
    k.FreeConsole()
    assert k.AttachConsole(pid),c.get_last_error()
    try:
        ids=(c.c_uint*8)()
        n=k.GetConsoleProcessList(ids,len(ids))
        members = set(ids[:n])
        assert 2<=n<=len(ids) and {pid,os.getpid()}<=members<={pid,os.getpid(),*owned},list(ids[:n])
        if kind=="close":
            k.GetConsoleWindow.restype=c.c_void_p
            window=k.GetConsoleWindow()
            assert window,"private console window is unavailable"
        else:
            handler=c.WINFUNCTYPE(c.c_int,c.c_uint)(lambda event:1)
            assert k.SetConsoleCtrlHandler(handler,True)
            assert k.GenerateConsoleCtrlEvent(0 if kind=="interrupt" else 1,0),c.get_last_error()
            time.sleep(.2)
    finally: k.FreeConsole()
    if kind=="close":
        # Detach the helper before posting WM_CLOSE. Otherwise the console
        # can terminate the sender along with the host it is testing.
        assert c.windll.user32.PostMessageW(c.c_void_p(window),0x10,0,0)


def options():
    if os.name!="nt": return {"start_new_session":True}
    info=sp.STARTUPINFO()
    info.dwFlags|=sp.STARTF_USESHOWWINDOW
    info.wShowWindow=sp.SW_HIDE
    return {"startupinfo":info,"creationflags":sp.CREATE_NEW_CONSOLE}


def signal_group(child,kind,owned=()):
    assert child.poll() is None
    if os.name=="nt":
        sp.run([sys.executable,"-B",__file__,HOST,"send",str(child.pid),kind,*map(str,owned)],
               creationflags=sp.CREATE_NO_WINDOW,check=True,timeout=8)
    else:
        assert os.getpgid(child.pid)==child.pid
        os.killpg(child.pid,{"interrupt":signal.SIGINT,"terminate":signal.SIGTERM,"hup":signal.SIGHUP}[kind])


def configure(work,delay=0):
    (work/"service.py").write_text(PLUGIN)
    data={"runtimes":{"py":{"python":sys.executable}},
          "rows":[{"id":"counter","name":"py:service","config":delay}]}
    file=work/"rutis.json"
    file.write_text(json.dumps(data))
    return file


@contextmanager
def session(work,mode,timeout=10):
    child=sp.Popen([HOST,mode,"--stdio","--wait-ready","--watch-config","--shutdown-timeout",str(timeout)],
                   cwd=work,env=ENV,stdin=sp.PIPE,stdout=sp.PIPE,stderr=sp.PIPE,text=True,**options())
    try:
        yield child
    finally:
        if child.poll() is None: child.kill()
        child.wait()
        child.stdin.close()
        child.stdout.close()
        if not child.stderr.closed:
            err=child.stderr.read()
            if err: print(err,file=sys.stderr)
            child.stderr.close()


def scenario(work,mode,kind,stuck=False):
    configure(work,30 if stuck else .05)
    with session(work,mode,.3 if stuck else 10) as p:
        data=receive(p)["value"]
        pid=data["runtimes"]["py"]
        assert request(p,"call",target="probe.pid")==pid
        with Process(pid) as runtime, Process(p.pid) as owner:
            signal_group(p,kind)
            code=p.wait(timeout=15)
            message=p.stderr.read()
            assert code==(2 if stuck else 0),(kind,mode,hex(code),message)
            assert runtime.exited(),pid
            assert (work/"cleanup").read_text().splitlines()==[str(pid)]
            if stuck:
                assert "counter: cleanup failed" in message and "shutdown timed out" in message,message
                assert not (work/"finished").exists()
            else:
                assert (work/"finished").exists()
                if os.name=="nt": assert runtime.ended()<=owner.ended()
            print("PASS",mode,kind,"timeout" if stuck else "clean",flush=True)


def reload_interrupt(work,mode):
    file=configure(work)
    with session(work,mode) as p:
        status=receive(p)["value"]
        pid=status["runtimes"]["py"]
        (work/"busy.py").write_text('from pathlib import Path\nimport os,time\nPath("block").write_text(str(os.getpid()))\ntime.sleep(60)\n')
        data=json.loads(file.read_text())
        data["rows"].append({"id":"new","name":"py:busy"})
        file.write_text(json.dumps(data))
        end=time.monotonic()+20
        while not (work/"block").exists() or not (work/"block").read_text():
            assert time.monotonic()<end and p.poll() is None
            time.sleep(.05)
        with Process(pid) as original,Process(int((work/"block").read_text())) as candidate:
            signal_group(p,"break" if os.name=="nt" else "hup")
            code=p.wait(15)
            message=p.stderr.read()
            assert code==0,(code,message)
            assert (work/"cleanup").read_text().splitlines()==[str(pid)]
            assert original.exited() and candidate.exited()
        print("PASS",mode,"signal interrupts pending reload and retires both processes",flush=True)


if __name__=="__main__":
    if len(sys.argv)>2 and sys.argv[2]=="send": trigger(int(sys.argv[3]),sys.argv[4],tuple(map(int,sys.argv[5:])))
    else:
        kinds=("interrupt","break","close") if os.name=="nt" else ("interrupt","terminate","hup")
        for mode in ("run","dev"):
            for kind in kinds:
                with tempfile.TemporaryDirectory(prefix="rutis signals ") as d:
                    scenario(Path(d),mode,kind)
            with tempfile.TemporaryDirectory(prefix="rutis stuck ") as d:
                scenario(Path(d),mode,kinds[1],True)
            with tempfile.TemporaryDirectory(prefix="rutis reloading ") as d:
                reload_interrupt(Path(d),mode)
