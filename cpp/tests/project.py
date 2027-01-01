"""Direct saves in a disposable copy of the actual C++ application."""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
import threading

ROOT = Path(__file__).resolve().parents[2]

EXE = ROOT/"target/ftlc/project/rutis-project.exe"
SOURCE = ROOT/"cpp"
LABEL = '? "host" : id'
SUFFIX = 'const char* suffix=" is not available"'


def prepare(root):
    for name in ("src","include"):
        shutil.copytree(SOURCE/name,root/"cpp"/name)
    (root/"rutis.json").write_text('{"rows":[]}',encoding="utf-8")


def save(root, name, *edits):
    path = root/"cpp"/name
    src = path.read_text(encoding="utf-8")
    for old,new in edits:
        if src.count(old)!=1:
            raise RuntimeError((name,old))
        src = src.replace(old,new)
    tmp = root/"saving"
    tmp.write_bytes(src.encode("utf-8"))
    for tries in range(20):
        try:
            tmp.replace(path)
            break
        except PermissionError:
            if tries==19:
                raise
            time.sleep(.005)


def fields(line):
    return {key:int(value) for key,value in re.findall(r"(\w+)=(\d+)",line)}


class Host:
    def __init__(self, directory, exe, *, timeout=60, env=None):
        self.proc = subprocess.Popen([exe, "dev", ".", "--project", "--stdio"], cwd=directory,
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


class Project(Host):
    def __init__(self, root, exe=EXE, **options):
        super().__init__(root,exe,**options)
        self.root = root
        self.ready = next(line for line in self.log if line.startswith("project ready "))

    def changed(self, name, *edits, count=1, reject=None):
        t0=time.perf_counter_ns()
        save(self.root,name,*edits)
        self.write_ms=(time.perf_counter_ns()-t0)/1e6
        while True:
            line = self.read()
            self.log.append(line)
            if line.startswith("project "):
                break
        action = "rejected" if reject else "applied"
        data = fields(line)
        if not line.startswith("project "+action+" ") or data.get("switched")!=(0 if reject else count):
            raise AssertionError(self.log[-7:])
        if (reject and reject not in line) or (not reject and data["generated"]!=count):
            raise AssertionError(line)
        return data


def single(host, name, *edits, count=1):
    row = host.changed(name,*edits,count=count)
    assert " mode=body " in host.log[-1], host.log[-1]
    assert row["parsed"]==row["lowered"]==row["ir"]==1, host.log[-1]
    assert row["functions"]==fields(host.ready)["functions"]
    return row


def standalone(root, exe):
    # No editor protocol, no control pipe, just save the application source.
    with subprocess.Popen([exe,"dev",".","--project"],cwd=root,stdin=subprocess.DEVNULL,
                          stdout=subprocess.PIPE,stderr=subprocess.STDOUT,encoding="utf-8") as proc:
        timer = threading.Timer(25,proc.kill)
        timer.start()
        try:
            def event(kind):
                for line in proc.stdout:
                    if line.startswith("project "):
                        assert line.startswith("project "+kind+" "), line
                        return line
                raise RuntimeError("watcher exited")
            event("ready")
            path = root/"cpp/src/core.cpp"
            original = path.read_bytes()
            path.write_bytes(original.replace(SUFFIX.encode(),b'const char* suffix=" changed on disk"'))
            line = event("applied")
            assert " mode=body " in line and fields(line)["ir"]==1, line
            assert fields(line)["switched"]==1 and "rutis::Impl::call" in line, line
            print(line.strip())
        finally:
            timer.cancel()
            if proc.poll() is None:
                proc.terminate()
            proc.wait()
    print("PASS saving a real source file with no controller")


def verify(root, exe, report=None):
    samples = []

    def record(name, line, observed):
        mode, reason = re.search(r" mode=(\w+) .* reason=(\S+)", line).groups()
        samples.append(dict(case=name, mode=mode, reason=reason, observed=observed,
                            counters=fields(line), raw=line))

    gate = subprocess.run([exe,"run","--project"],cwd=root,text=True,capture_output=True,timeout=15)
    assert gate.returncode==1 and gate.stderr=="rutis-host: unknown option --project\n", gate
    with Project(root,exe,env=dict(os.environ,RUTIS_FTLC_INDEX="Value::size",RUTIS_FTLC_VERIFY="1")) as host:
        print(host.ready)
        assert any("bound rutis::Value::size" in line for line in host.log)
        assert any("-> rutis::Value::is_array@" in line for line in host.log)
        bound = fields(host.ready)["bound"]
        assert fields(host.ready)["parsed"]>300 and fields(host.ready)["lowered"]>300
        assert bound>300 and f"project check linked={bound} failed=0" in host.log
        print(f"PASS linked all {bound} bound bodies and checked host relocation targets")
        def provider():
            return host.request("status")["services"]["rutis/loader"]
        def absent():
            return host.request("call",ok=False,target="absent.get",args=list(range(7)))
        assert provider()=="host" and absent()=="service absent is not available"
        record("initial", host.ready, provider())
        short = '? (name.size()<42 ? "short" : "long") : id'
        single(host,"src/loader.cpp",(LABEL,'?  "host" : id'),count=0)
        single(host,"src/loader.cpp",('?  "host" : id',short))
        record("function", host.log[-1], provider())
        assert provider()=="short"
        single(host,"src/loader.cpp",("name.size()<42","name.size()<2"))
        assert provider()=="long"
        single(host,"src/loader.cpp",("name.size()<2","name.size() < 2"),count=0)
        print(host.log[-1])
        row = single(host,"src/core.cpp",(SUFFIX,'const char* suffix=" is offline"'))
        assert row["regions"]==2 and row["reclaimed"]==3
        assert host.log[-1].endswith("rutis::Impl::call")
        assert absent()=="service absent is offline"
        prefix = 'auto message = "service "'
        branch = 'auto message = (name.size()>2 ? "unknown " : "service ")'
        single(host,"src/core.cpp",(prefix,branch))
        assert absent()=="unknown absent is offline" and provider()=="long"
        single(host,"src/core.cpp",(branch,prefix))
        assert absent()=="service absent is offline"
        host.changed("src/core.cpp",('" is offline"','" is offline" + '),reject="compile-error")
        assert absent()=="service absent is offline"
        host.changed("src/core.cpp",('const char* suffix=" is offline" + ',SUFFIX))
        assert absent()=="service absent is not available"
        host.changed("src/core.cpp",("~Scope() { stack.pop_back(); }","~Scope() { stack.bad_pop(); }"),
                     reject="compile-error")
        assert " mode=full " in host.log[-1] and absent()=="service absent is not available"
        host.changed("src/core.cpp",("~Scope() { stack.bad_pop(); }","~Scope() { stack.pop_back(); }"),count=0)
        print("PASS member code, branch, whitespace, exception unwinding, compile failure and recovery")
        # The parser must discard a failed speculative tree, then establish
        # a new healthy snapshot before serving another incremental request.
        host.changed("src/loader.cpp",("name.size() < 2","name.unknown_rutis_member() < 2"),
                     reject="compile-error")
        record("invalid-member", host.log[-1], provider())
        assert samples[-1]["mode"]=="full" and samples[-1]["observed"]=="long"
        host.changed("src/loader.cpp",("name.unknown_rutis_member() < 2","name.size() < 2"),count=0)
        record("repair", host.log[-1], provider())
        single(host,"src/loader.cpp",("name.size() < 2","name.size() < 42"))
        record("after-repair", host.log[-1], provider())
        assert provider()=="short"
        single(host,"src/loader.cpp",("name.size() < 42","name.size() < 2"))
        assert provider()=="long"
        # Directives must be evaluated by the full preprocessor. The active
        # branch is unchanged, even though the other branch does not compile.
        line = '    Json rows = Json::object(), processes = Json::object(), services=Json::object();'
        guarded = '#ifdef RUTIS_PROJECT\n'+line+'\n#else\n    bad inactive branch;\n#endif'
        host.changed("src/loader.cpp",(line,guarded),count=0)
        record("preprocessor", host.log[-1], provider())
        assert samples[-1]["mode"]=="full" and samples[-1]["observed"]=="long"
        single(host,"src/loader.cpp",("name.size() < 2","name.size() < 40"))
        assert provider()=="short"
        single(host,"src/loader.cpp",("name.size() < 40","name.size() < 2"))
        assert provider()=="long"
        host.changed("src/loader.cpp",(guarded,line),count=0)
        assert " mode=full " in host.log[-1]
        print("PASS failed semantic edit retains old code, recovery returns to incremental parsing")
        # Add a real cross-unit call, then change only its callee. Do not
        # change the size of two-element arrays used for response encoding.
        original = "if (dot == std::string::npos"
        edge = "if (args.size()==42 || dot == std::string::npos"
        row = single(host,"src/main.cpp",(original,edge))
        assert row["calls"]==fields(host.ready)["calls"]+1 and absent()=="service absent is not available"
        size = "if (is_array()) return data_.array->size();"
        new = "if (is_array()) return data_.array->size()==7 ? 42 : data_.array->size();"
        row = single(host,"src/value.cpp",(size,new))
        assert row["callers"]>=2 and absent()=="expected service.method"
        print(host.log[-1])
        single(host,"src/value.cpp",(new,size))
        assert absent()=="service absent is not available"
        removed = single(host,"src/main.cpp",(edge,original))
        assert removed["calls"]==fields(host.ready)["calls"]
        again = single(host,"src/value.cpp",(size,new))
        assert again["callers"]==row["callers"]-1 and absent()=="service absent is not available"
        single(host,"src/value.cpp",(new,size))
        print("PASS automatic cross-unit dependency, one switched callee, unchanged caller sees new result")
        # request() now has its own bound entry. Check the running bridge.
        single(host,"src/main.cpp",("unknown operation ","unknown command "))
        assert host.request("bad",ok=False)=="unknown command bad"
        single(host,"src/main.cpp",("unknown command ","unknown operation "))
        # One unsupported function must veto the complete image, even though
        # the other function in the same write was previously hot-reloadable.
        # The FTLC-generated startup wrapper and main.user have different
        # addresses. Use a real unbound method and a bound one.
        host.changed("src/supervisor.cpp",("plugin declaration changed","declaration mismatch"),
                     ("release failed: ","unpublished: "),
                     reject="rebuild-required unbound")
        assert host.request("bad",ok=False)=="unknown operation bad"
        assert host.request("call",target="bad",ok=False)=="expected service.method"
        assert provider()=="long"
        print(host.log[-1])
        host.changed("src/supervisor.cpp",("declaration mismatch","plugin declaration changed"),
                     ("unpublished: ","release failed: "),count=0)
        single(host,"src/main.cpp",("expected service.method","expected\"\n            \" service.method"),count=0)
        print("PASS mixed batch rollback and line number movement")
        guarded = 'if (is_null()) return empty;\n    if (!is_object()) throw std::invalid_argument("expected object");'
        edited = guarded.replace("expected object","expected an object")
        dot = "auto dot = target.rfind('.');"
        use_items = 'if (target=="test.items") (void)args.items();\n    '+dot
        single(host,"src/main.cpp",(dot,use_items))
        def items_error():
            return host.request("call",ok=False,target="test.items",args=[])
        assert items_error()=="expected object"
        single(host,"src/value.cpp",(guarded,edited))
        assert items_error()=="expected an object"
        assert provider()=="long"
        single(host,"src/value.cpp",(edited,guarded))
        assert items_error()=="expected object"
        single(host,"src/main.cpp",(use_items,dot))
        print("PASS overloaded function with a local static initializer guard")
        before = "bool empty() const { return size()==0; }"
        after = "bool empty() const { return size()<=1; }"
        host.changed("include/rutis/value.hpp",(before,after))
        record("public-header", host.log[-1], provider())
        assert samples[-1]["mode"]=="full" and samples[-1]["counters"]["parsed"]>300
        host.changed("include/rutis/value.hpp",(after,before))
        host.changed("src/loader.cpp",("Json Host::status() const {","Json Host::status()  const {"),
                     ('"long"','"not published"'),reject="rebuild-required declarations")
        record("declaration", host.log[-1], provider())
        assert samples[-1]["observed"]=="long"
        host.changed("src/loader.cpp",("Json Host::status()  const {","Json Host::status() const {"),
                     ('"not published"','"long"'),count=0)
        assert provider()=="long"
        print("PASS inline header, rejected declaration retains live implementation")
    with Project(root,exe) as host:
        assert host.initial["services"]["rutis/loader"]=="long"
    print("PASS restart reapplies saved edits against embedded baseline")
    if report:
        report.write_text(json.dumps(samples, indent=2)+"\n", encoding="utf8")


def lifetime(root, exe):
    # Cross the former 128-edit compaction boundary in one process. Keep
    # the source shape fixed to make accidental arena growth observable.
    with Project(root,exe,timeout=100) as host:
        def marker(n):
            return f'? "rev{n:04d}" : id' if n else LABEL
        for i in range(1,137):
            row=single(host,"src/loader.cpp",(marker(i-1),marker(i)))
            assert host.request("status")["services"]["rutis/loader"]==f"rev{i:04d}"
            assert row["regions"]==1 and row["reclaimed"]==i-1
            assert row["images"]==1 and row["retired"]==i-1 and row["release_errors"]==0
            assert row["literal_bytes"]>0 and row["freed_literals"]==(i-1)*row["literal_bytes"]
            sizes=tuple(row[k] for k in ("ast_bytes","shared_bytes","jit_bytes","pinned_bytes","pins"))
            if i==1:
                baseline=sizes
            assert baseline==sizes,(i,baseline,sizes)
        print("PASS 136 saves, 135 reclaimed ASTs and code images, constant arena and page use")


def escaping(root,exe):
    # Capture a raw pointer *returned by project code* as an integer in
    # the external test. Never accept addresses from the control channel.
    with Project(root,exe,env=dict(os.environ,RUTIS_FTLC_VERIFY="1")) as host:
        dot = "auto dot = target.rfind('.');"
        probe = ('if (target=="test.pointer") return (unsigned long)args.type_name();\n    '
                 'if (target=="test.text") return args.type_name();\n    '+dot)
        single(host,"src/main.cpp",(dot,probe))
        def read(op):
            return host.request("call",target="test."+op,args=[])
        assert read("text")=="array"
        def change(a,b):
            row=single(host,"src/value.cpp",('case List: return "'+a+'";','case List: return "'+b+'";'))
            assert read("text")==b
            return read("pointer"),row
        first,r1=change("array","list-a")
        second,r2=change("list-a","list-b")
        third,r3=change("list-b","list-a")
        assert first==third and first!=second
        assert r2["pins"]==r3["pins"]==r1["pins"]+1
        assert r3["retired"]==2 and r3["images"]==2
        print("PASS returned const char* retains its address across code retirement and reuse")
        # A failed multi-function save cannot publish new pages or pins.
        old='if (stopping.exchange(true)) std::_Exit(2);'
        revised=old.replace('_Exit(2)','_Exit(3)')
        newprobe=probe.replace('test.text','test.new-key')
        rejected=host.changed("src/main.cpp",(old,revised),(probe,newprobe),reject="rebuild-required active root")
        for key in ("jit_bytes","images","retired","pins","pinned_bytes","freed_literals"):
            assert rejected[key]==r3[key],key
        assert read("pointer")==first and read("text")=="list-a"
        host.changed("src/main.cpp",(revised,old),(newprobe,probe),count=0)
        assert read("pointer")==first
        print("PASS active root veto leaves old images and pinned pointers unchanged")


def buffers(root,exe):
    import msvcrt
    sys.path.insert(0,str(SOURCE/"project"))
    from editor import Editor,EditError
    key="cpp/src/loader.cpp"
    path=root/key
    before=path.read_text(encoding="utf-8")
    def encode(text):
        return b"\xef\xbb\xbf"+text.replace("\n","\r\n").encode()
    path.write_bytes(encode(before))
    def rejected(error,cb):
        try:
            cb()
        except EditError as exc:
            assert error in str(exc),exc
            return
        raise AssertionError("expected "+error)
    with Project(root,exe) as host:
        def value():
            return host.request("status")["services"]["rutis/loader"]
        with Editor(host.proc.stdin,host.proc.stdout,on_log=host.log.append) as ed:
            rejected("unknown-source",lambda:ed.open("cpp/src/../../rutis.json"))
            rejected("unknown-source",lambda:ed.open("cpp/include/rutis/value.hpp"))
            assert ed.open(key)==before
            v=ed.versions[key]
            try:
                with path.open("r+b"):
                    raise AssertionError("second writer acquired the open document")
            except PermissionError:
                pass
            a='? "first" : id'
            b='?\n\t"next" : id'
            rejected("missing-context",lambda:ed.edit(key,(LABEL,a),("missing-constant",b)))
            rejected("ambiguous-context",lambda:ed.edit(key,("return ","RETURN ")))
            assert path.read_bytes()==encode(before) and ed.open(key)==before
            line=ed.edit(key,(LABEL,a))
            data=fields(line)
            assert data["buffered"]==data["switched"]==1 and data["durable"]==0
            assert data["open_us"]==data["read_us"]==0 and value()=="first"
            rejected("stale-version",lambda:ed.edit(key,(a,b),version=v))
            rejected("compile-error",lambda:ed.edit(key,(a,'? 404_unknown : id')))
            assert value()=="first" and ed.open(key)==before.replace(LABEL,a)
            assert path.read_bytes()==encode(before.replace(LABEL,a))
            # Simulate a write veto from an independent file-range lock.
            with path.open("rb",buffering=0) as busy:
                msvcrt.locking(busy.fileno(),msvcrt.LK_NBLCK,1)
                try:
                    rejected("file-busy",lambda:ed.edit(key,(a,b)))
                finally:
                    msvcrt.locking(busy.fileno(),msvcrt.LK_UNLCK,1)
            assert value()=="first" and ed.open(key)==before.replace(LABEL,a)
            assert path.read_bytes()==encode(before.replace(LABEL,a))
            ed.edit(key,(a,b))
            assert value()=="next" and ed.open(key)==before.replace(LABEL,b)
            ed.flush(key)
            assert path.read_bytes()==encode(before.replace(LABEL,b))
            # Unleased files still use the directory watcher.
            host.changed("src/core.cpp",(SUFFIX,'const char* suffix=" changed elsewhere"'))
            assert host.request("call",target="absent.get",ok=False)=="service absent changed elsewhere"
            print("PASS versioned in-memory saves, BOM/CRLF, stale/ambiguous edits, semantic and disk vetoes")
        assert path.read_bytes()==encode(before.replace(LABEL,b))
        host.changed("src/loader.cpp",(b,LABEL))
        assert value()=="host"
        with Editor(host.proc.stdin,host.proc.stdout,durable=True) as ed:
            assert ed.open(key)==before
            receipt=ed.edit(key,(LABEL,a))
            assert fields(receipt)["durable"]==1 and value()=="first"
            assert path.read_text(encoding="utf-8-sig")==before.replace(LABEL,a)
        assert not any("project applied " in x and "buffered=1 " not in x
                       and "switched=0 " in x for x in host.log)
    with Project(root,exe) as restarted:
        assert restarted.initial["services"]["rutis/loader"]=="first"
    print("PASS release to normal editor, durable save and restart")


def plugin(root, exe):
    (root/"reader.py").write_text("""
from rutis import define_plugin
def apply(ctx, config):
    class Reader:
        count = 0
        async def inc(self):
            self.count += 1
            return self.count
    ctx.provide("reader", Reader())
plugin = define_plugin(apply)
""",encoding="utf-8")
    config = {"format":1,"runtimes":{"py":{"python":sys.executable}},
              "rows":[{"id":"reader","name":"py:reader"}]}
    (root/"rutis.json").write_text(json.dumps(config),encoding="utf-8")
    env = dict(os.environ,PYTHONDONTWRITEBYTECODE="1",RUTIS_PYTHON_PATH=str(ROOT/"python/rutis"))
    env["RUTIS_FTLC_INDEX"] = "Host::status"
    with Project(root,exe,env=env) as host:
        assert host.initial["runtimes"] and host.request("call",target="reader.inc")==1
        row = host.initial["rows"]["reader"]
        assert row["state"]=="running", row
        host.changed("src/loader.cpp",('return "running";','return "active";'),
                     (LABEL,'? "builtin" : id'),count=2)
        print(host.log[-1])
        after = host.request("status")
        assert after["services"]["rutis/loader"]=="builtin"
        assert after["rows"]["reader"]==dict(row,state="active")
        assert host.initial["runtimes"]==after["runtimes"]
        assert host.request("call",target="reader.inc")==2
        marker = " bound rutis::Host::status"
        origin = next(line for line in host.log if marker in line)
        line = int(origin.split(marker)[0].split(":")[-1])
        first = len(host.log)
        single(host,"src/loader.cpp",('return "active";','return\n            "online";'))
        assert f"cpp/src/loader.cpp:{line+1}"+marker in host.log[first:]
        single(host,"src/loader.cpp",('? "builtin" : id','? "native" : id'))
        current = host.request("status")
        assert current["services"]["rutis/loader"]=="native"
        assert current["rows"]["reader"]==dict(row,state="online")
        assert host.initial["runtimes"]==current["runtimes"]
        assert host.request("call",target="reader.inc")==3
        print("PASS two functions in one save, shifted source index, same plugin PID, generation and live counter")


def main():
    if not __debug__:
        raise SystemExit("Enable Python assertions")
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--exe",type=Path,default=EXE)
    cli.add_argument("--python",action="store_true")
    cli.add_argument("--report", type=Path, help="save actual frontend counters and service replies")
    args = cli.parse_args()
    for test in ([standalone,verify,lifetime,escaping,buffers,plugin] if args.python else [standalone,verify,lifetime,escaping,buffers]):
        with tempfile.TemporaryDirectory(prefix="rutis project ") as tmp:
            prepare(Path(tmp))
            test(Path(tmp),args.exe.resolve(), *([args.report] if test is verify else []))


if __name__=="__main__":
    main()
