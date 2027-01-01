"""Drive actual disk saves. The existing stdio interface only inspects or calls live services."""
import argparse
import json
import os
import shutil
from pathlib import Path
import subprocess
import sys
import tempfile
import threading

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_HOST = ROOT/"target/ftlc/resident/rutis-host-ftlc.exe"


class Host:
    def __init__(self, directory, exe=DEFAULT_HOST, *, timeout=60, env=None, mode="--resident"):
        self.proc = subprocess.Popen([exe, "dev", ".", mode, "--stdio"], cwd=directory,
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            text=True, encoding="utf-8", env=env)
        self.watchdog = threading.Timer(timeout, self.proc.kill)
        self.watchdog.daemon = True
        self.watchdog.start()
        self.log = []
        try:
            self.initial = self._reply()["value"]
        except BaseException:
            self.close()
            raise

    def read(self):
        line = self.proc.stdout.readline()
        if not line:
            raise RuntimeError(f"host exited ({self.proc.poll()}) {self.log[-10:]}")
        return line.rstrip("\r\n")

    def event(self, expected):
        while True:
            line = self.read()
            if line.startswith(("reloaded ", "rejected ", "rutis> ")):
                if line != expected:
                    raise AssertionError((line, expected, self.log[-10:]))
                return
            self.log.append(line)

    def _reply(self):
        while True:
            line = self.read()
            if line.startswith("rutis> "):
                return json.loads(line[7:])
            self.log.append(line)

    def request(self, op, *, ok=True, **fields):
        self.proc.stdin.write(json.dumps(dict(op=op, **fields))+"\n")
        self.proc.stdin.flush()
        reply = self._reply()
        if reply["ok"] != ok:
            raise AssertionError(reply)
        return reply["value" if ok else "error"]

    def close(self):
        try:
            self.proc.stdin.close()
            if self.proc.wait(timeout=10):
                raise RuntimeError(f"host failed {self.log[-10:]}")
        finally:
            self.watchdog.cancel()
            if self.proc.poll() is None:
                self.proc.kill()
                self.proc.wait()
            self.proc.stdout.close()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()


def gate(exe, directory):
    result = subprocess.run([exe, "run", "--resident"], cwd=directory, capture_output=True,
                            text=True, timeout=20)
    assert result.returncode==1 and result.stderr=="rutis-host: unknown option --resident\n", result
    result = subprocess.run([exe, "dev", ".", "--stdio"], cwd=directory, capture_output=True,
                            text=True, input='{"op":"shutdown"}\n', timeout=20, check=True)
    assert "rutis/compute" not in result.stdout and "reloaded " not in result.stdout


def standalone(exe):
    # The normal author workflow has no controller, stdin or wire messages.
    with tempfile.TemporaryDirectory(prefix="rutis 中文 ") as tmp:
        directory = Path(tmp)/"example"
        shutil.copytree(ROOT/"cpp/resident/example",directory)
        proc = subprocess.Popen([exe,"dev",directory,"--resident"], stdin=subprocess.DEVNULL,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, encoding="utf-8")
        timer = threading.Timer(30,proc.kill)
        timer.start()
        try:
            def expect(line):
                actual = proc.stdout.readline().rstrip("\r\n")
                assert actual==line, (actual,line)
            expect("reloaded transform.cpp #1 eval(3)=6 eval(-2)=-4")
            expect("reloaded unavailable.cpp #2 absent.get verified")
            expect("resident: running")
            path = directory/"transform.cpp"
            src = path.read_text(encoding="utf-8")
            path.write_text(src.replace("2 * x","3 * x"),encoding="utf-8")
            expect("reloaded transform.cpp #3 eval(3)=9 eval(-2)=-6")
            path.write_text(src.replace("== 7","== 9"),encoding="utf-8")
            expect("transform.cpp:5:15: error: static assertion failed")
            for line in proc.stdout:
                if line.startswith("rejected "):
                    assert line.rstrip()=="rejected transform.cpp (running #3) compile-error", line
                    break
            else:
                raise AssertionError("missing compiler rejection")
            path.write_text(src,encoding="utf-8")
            expect("reloaded transform.cpp #4 eval(3)=6 eval(-2)=-4")
        finally:
            timer.cancel()
            if proc.poll() is None:
                proc.terminate()
            proc.wait()
            proc.stdout.close()


def verify(exe, directory):
    path = directory/"transform.cpp"
    first = "constexpr int transform(int x,int state){return x*2+state;}"
    second = first.replace("x*2","x*3")
    path.write_text(first, encoding="utf-8")
    gate(exe, directory)
    with Host(directory, exe) as c:
        assert c.log==["reloaded transform.cpp #1 eval(3)=6 eval(-2)=-4"], c.log
        assert c.initial["rows"]["resident"]["state"]=="running"
        for op in ("edit","snapshot"):
            assert c.request(op,ok=False)==f"unknown operation {op}"
        def call(method, *args):
            return c.request("call", target="rutis/compute."+method, args=args)
        assert call("step",3)==6
        # Same length and identical modification time, replaced by rename.
        stamp = path.stat().st_mtime_ns
        tmp = directory/"saved.tmp"
        tmp.write_text(second, encoding="utf-8")
        os.utime(tmp, ns=(stamp,stamp))
        tmp.replace(path)
        c.event("reloaded transform.cpp #2 eval(3)=15 eval(-2)=0")
        assert call("eval",1)==9
        path.write_text(second, encoding="utf-8")
        for text, why in [
            ("", "expected 1..65536 bytes"),
            ("a"*65537, "expected 1..65536 bytes"),
            (first+"\0","unexpected NUL"),
            ("int fail(;", "compile-error"),
            ("long transform(int x,int state){return 3;}", "compile-error"),
            (first+"\nstatic_assert(transform(1,0)==5);", "compile-error"),
        ]:
            path.write_bytes(text.encode())
            # Also check that a deletion between two invalid saves is observed.
            c.event("rejected transform.cpp (running #2) "+why)
            assert path.read_bytes()==text.encode()
            assert call("eval",1)==9 and call("state")==6
            if not text:
                path.unlink()
                c.event("rejected transform.cpp (running #2) file unavailable")
        assert any("transform.cpp" in line for line in c.log), c.log
        path.write_text(first+"\nstatic_assert(transform(1,0)==2);",encoding="utf-8")
        c.event("reloaded transform.cpp #3 eval(3)=12 eval(-2)=2")
        msg = directory/"unavailable.cpp"
        msg.write_text('const char* unavailable(){return " updated";}',encoding="utf-8")
        c.event("reloaded unavailable.cpp #4 absent.get verified")
        msg.write_text('const char* unavailable(){return nullptr;}',encoding="utf-8")
        c.event("rejected unavailable.cpp (running #4) expected literal suffix")
        msg.write_text('const char* unavailable(){ broken;',encoding="utf-8")
        c.event("rejected unavailable.cpp (running #4) compile-error")
        assert any("unavailable.cpp" in line for line in c.log)
        assert c.request("call",target="absent.get",ok=False)=="service absent updated"
        msg.write_text('const char* unavailable(){return " 更新";}',encoding="utf-8")
        c.event("reloaded unavailable.cpp #5 absent.get verified")
        assert c.request("call",target="absent.get",ok=False)=="service absent 更新"
        assert c.request("status")==c.request("reload")==c.initial
        assert call("eval",1)==8 and call("state")==6
        for i in range(30):
            tmp.write_text(f"int transform(int x,int state){{return x+state+{i};}}",encoding="utf-8")
            tmp.replace(path)
        while True:
            line=c.read()
            assert line.startswith("reloaded transform.cpp #"),line
            if line.endswith("eval(3)=38 eval(-2)=33"):
                break
        assert call("eval",4)==39 and call("state")==6
    with Host(directory,exe) as c:
        assert c.request("call",target="rutis/compute.eval",args=[4])==33
        assert c.request("call",target="absent.get",ok=False)=="service absent 更新"


def consumer(exe, directory):
    (directory/"reader.py").write_text("""
from rutis import define_plugin

def apply(ctx, config):
    compute = ctx.use("rutis/compute")
    class Reader:
        async def read(self, x): return compute.eval(x)
    ctx.provide("reader", Reader())

plugin = define_plugin(apply, inject=["rutis/compute"])
""", encoding="utf-8")
    config = {"format":1, "runtimes":{"py":{"python":sys.executable}},
              "rows":[{"id":"reader","name":"py:reader"}]}
    (directory/"rutis.json").write_text(json.dumps(config), encoding="utf-8")
    env = dict(os.environ, PYTHONDONTWRITEBYTECODE="1", RUTIS_PYTHON_PATH=str(ROOT/"python/rutis"))
    with Host(directory, exe, env=env) as c:
        def read():
            return c.request("call", target="reader.read", args=[3])
        assert c.initial["runtimes"] and read()==3
        for i in range(1, 11):
            (directory/"transform.cpp").write_text(f"int transform(int x,int state){{return x+{i};}}", encoding="utf-8")
            c.event(f"reloaded transform.cpp #{i} eval(3)={3+i} eval(-2)={-2+i}")
            assert read()==3+i
        assert c.request("status")==c.initial


def main():
    if not __debug__:
        raise SystemExit("Enable Python assertions")
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--exe", type=Path, default=DEFAULT_HOST)
    cli.add_argument("--python", action="store_true", help="also use the in-repo Python SDK")
    args = cli.parse_args()
    exe = args.exe.resolve()
    standalone(exe)
    print("PASS direct editing without stdin or controller")
    with tempfile.TemporaryDirectory(prefix="rutis files ") as tmp:
        root = Path(tmp)
        (root/"rutis.json").write_text('{"rows":[]}',encoding="utf-8")
        verify(exe,root)
        print("PASS source edits, opt-in, replacement, rollback, recovery, rapid saves, restart")
    if args.python:
        with tempfile.TemporaryDirectory() as tmp:
            consumer(exe,Path(tmp))
            print("PASS Python consumer and stable runtime PID")


if __name__=="__main__":
    main()
