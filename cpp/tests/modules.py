"""Functional acceptance. Edit real source files with one live Rutis host."""
import json
import os
from pathlib import Path
from queue import Queue
import shutil
import subprocess
import sys
import tempfile
import threading
import time

CPP = Path(__file__).resolve().parents[1]
HOST = Path(sys.argv[1]).resolve()
ENV = dict(os.environ, RUTIS_PYTHON_PATH=str(CPP.parent/"python/rutis"),
           PYTHONDONTWRITEBYTECODE="1", PYTHONUTF8="1")


def run(*args, ok=True):
    result = subprocess.run([HOST, *args], capture_output=True, encoding="utf8",
                            errors="replace", env=ENV, timeout=40)
    assert (result.returncode == 0) == ok, (result.stdout, result.stderr)
    return result.stdout if ok else result.stderr


def live(root):
    p = subprocess.Popen([HOST, "dev", root, "--stdio"], stdin=subprocess.PIPE,
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                         encoding="utf8", errors="replace", env=ENV)
    lines = Queue()
    def collect():
        for raw in p.stdout:
            lines.put(raw.strip())
        lines.put(None)
    threading.Thread(target=collect, daemon=True).start()

    def read(prefix="rutis> "):
        end = time.monotonic()+40
        while True:
            line = lines.get(timeout=max(0.01, end-time.monotonic()))
            assert line is not None, ("host exited", p.wait())
            if not line.startswith("rutis> "):
                print(line, flush=True)
            if line.startswith(prefix):
                return line
            assert not line.startswith("rutis-host: reload"), line

    def reply():
        obj = json.loads(read()[7:])
        assert obj["ok"], obj
        return obj["value"]

    def request(op="status", **data):
        p.stdin.write(json.dumps(dict(op=op, **data))+"\n")
        p.stdin.flush()
        return reply()

    def call(name, *args):
        return request("call", target=name, args=args)

    def generations():
        status = request()
        assert all(row["state"]=="running" for row in status["rows"].values()), status
        return {k:v["generation"] for k,v in status["rows"].items()}

    def edit(file, text, fail=""):
        (root/file).write_text(text, encoding="utf8")
        line = read("rutis-host: reload")
        if fail:
            assert "rejected" in line and fail in line and "nothing changed" in line, line
        else:
            assert "reloaded " in line, line
        return generations()

    try:
        reply()
        g = generations()
        ticket=request("start",target="welcome.wait")
        assert request("result",ticket=ticket)=={"done":False}
        assert call("audit.count")==0
        (root/"release").touch()
        for _ in range(300):
            result=request("result",ticket=ticket)
            if result["done"]: break
            time.sleep(.01)
        assert result=={"done":True,"value":42},result
        print("PASS independent call during Python await",flush=True)
        assert call("welcome.read")==1 and call("audit.count")==1
        info=request("inspect")
        assert info["graph"]["welcome"]["bindings"]["counter"]["owner"]=="counter",info
        assert info["graph"]["counter"]["calls"]["counter.next"]==1,info
        assert info["graph"]["audit"]["resources"]["listeners"]==1,info
        assert info["modules"]["counter"]["backend"] in ("ftlc-memory","ftlc-native","platform-cxx")
        assert info["resources"]["wire_calls"]==0
        print("PASS Python -> native -> native event", g, info["modules"]["counter"]["backend"],flush=True)
        header = "counter/step.hpp"
        old = (root/header).read_text()
        g2 = edit(header, old.replace("return increment;", "return increment*2;"))
        assert g2["audit"]==g["audit"] and all(g2[k]!=g[k] for k in ("welcome","counter"))
        assert call("welcome.read")==3 and call("audit.count")==2
        print("PASS header, state transfer and dependent restart", g2, flush=True)
        src = "counter/plugin.cpp"
        first = (root/src).read_text()
        assert edit(src, first+"\nint broken = ;", "compile-error")==g2
        if info["modules"]["counter"]["backend"]=="ftlc-native":
            diagnostics = {
                "return-local-addr": "int* bad() { int n=3; return &n; }",
                "dangling": 'void bad(){std::string_view v=std::string("gone");}',
                "use-after-move": 'void bad(){std::string a="x"; auto b=std::move(a); auto c=a;}',
                "resource-copy": "struct A{int* x; ~A(){delete x;}}; void bad(A a){ A b=a; }",
                "iterator-invalidation": "void bad(std::vector<int>& v){for(int n:v) v.push_back(n);}",
            }
            for kind,code in diagnostics.items():
                assert edit(src,first+"\n"+code+"\n","compile-error")==g2,kind
                assert call("counter.value")==3
            print("PASS FTLC lifetime diagnostics and rejected edits",flush=True)
        assert call("welcome.read")==5 and call("audit.count")==3
        second = (root/"updates/counter-v2.cpp").read_text()
        reject = second.replace("ctx.save(record);", 'ctx.save(record); ctx.fail("migration rejected");')
        assert edit(src, reject, "counter: migration rejected")==g2
        assert call("counter.value")==5 and call("welcome.read")==7
        assert call("audit.count")==4
        g3 = edit(src, second)
        assert g3["audit"]==g2["audit"] and call("counter.value")==7
        assert call("counter.details")=={"count":7,"label":"requests"}
        assert call("welcome.read")==9 and call("audit.count")==5
        print("PASS compiler error, migration rollback, versioned migration", g3, flush=True)
        py = (root/"welcome.py").read_text()
        assert edit("welcome.py", "invalid syntax here\n", "rejected")==g3
        assert call("welcome.read")==11
        g4 = edit("welcome.py", py.replace("return counter.next()", "return counter.next()+1000"))
        assert g4["counter"]==g3["counter"] and g4["audit"]==g3["audit"] and g4["welcome"]!=g3["welcome"]
        assert call("welcome.read")==1013 and call("audit.count")==7
        audit = "audit/plugin.cpp"
        observer = (root/audit).read_text()
        (root/"release").unlink()
        ticket=request("start",target="welcome.wait")
        assert request("result",ticket=ticket)=={"done":False}
        g5 = edit(audit, observer.replace("ctx.state())+1", "ctx.state())+3"))
        assert g5["counter"]==g4["counter"] and g5["welcome"]==g4["welcome"] and g5["audit"]!=g4["audit"]
        (root/"release").touch()
        for _ in range(300):
            result=request("result",ticket=ticket)
            if result["done"]: break
            time.sleep(.01)
        assert result=={"done":True,"value":42}
        print("PASS unrelated request survived native reload",flush=True)
        assert call("welcome.read")==1015 and call("audit.count")==10
        print("PASS Python rollback, observer replacement and cleanup", g5, flush=True)
        cfg = json.loads((root/"rutis.json").read_text())
        cfg["rows"][1]["config"]["increment"]="invalid"
        assert edit("rutis.json", json.dumps(cfg), "increment")==g5
        cfg["rows"][1]["config"]["increment"]=3
        edit("rutis.json", json.dumps(cfg))
        assert call("welcome.read")==1021 and call("audit.count")==13
        print("PASS config transaction", flush=True)
        # Explicit dependency on an external service, without a second graph.
        client = observer.replace('ctx.on("counter.changed");','ctx.require("welcome");')
        client = client.replace('ctx.reply(ctx.state());','ctx.reply(ctx.call("welcome","read"));')
        edit(audit,client)
        assert call("audit.count")==1027
        print("PASS native -> Python -> native",flush=True)
        cfg["rows"].append({"group":True, "id":"tenant", "instanced":True, "config":[
            {"id":"private", "name":"cpp:counter", "config":{"increment":2}}]})
        edit("rutis.json",json.dumps(cfg))
        for tenant in ("alice","bob"):
            call("rutis/loader.create_instance","tenant",tenant)
        def local(tenant):
            return request("call",instance=tenant,service="counter",method="next")
        assert [local("alice"),local("alice"),local("bob")]==[4,8,4]
        assert call("counter.value")==27
        call("rutis/loader.close_instance","alice")
        assert local("bob")==8
        call("rutis/loader.close_instance","bob")
        print("PASS independent native instance state and scoped services",flush=True)
        handles = """#include <rutis/module.hpp>
void plugin(rutis::Module& ctx) {
    if (ctx.defining()) {
        ctx.provide("audit","keep");
        ctx.provide("audit","reuse");
        ctx.provide("audit","negative");
        ctx.provide("audit","unused");
        ctx.provide("audit","many");
        return;
    }
    if (ctx.method("keep")) {
        auto v=ctx.integer(17);
        ctx.save(ctx.integer(v.slot));
        ctx.reply(v);
    }
    if (ctx.method("reuse")) {
        ctx.integer(23);
        auto old=ctx.number(ctx.state());
        ctx.save(ctx.integer(0));
        ctx.reply(rutis::Module::Value{old});
    }
    if (ctx.method("negative")) ctx.reply(rutis::Module::Value{-9223372036854775807LL-1});
    if (ctx.method("unused")) ctx.reply(rutis::Module::Value{ctx.integer(9).slot+1});
    if (ctx.method("many")) {
        auto first=ctx.integer(11);
        for (int i=0;i<600;++i) ctx.integer(i);
        auto last=ctx.integer(31);
        ctx.reply(ctx.integer(ctx.number(first)+ctx.number(last)));
    }
}
"""
        edit(audit,handles)
        assert call("audit.keep")==17
        def rejected(method):
            p.stdin.write(json.dumps(dict(op="call",target="audit."+method,args=[]))+"\n")
            p.stdin.flush()
            error=json.loads(read()[7:])
            assert not error["ok"] and "invalid or stale module value" in error["error"],error
        rejected("reuse")
        edit(audit,handles+"\n// replace executable image\n")
        for method in ("reuse","negative","unused"):
            rejected(method)
        assert call("audit.many")==42
        print("PASS call-scoped handles, reload, invalid signed values and multiple pages",flush=True)
        from checked_modules import graph,compiler
        backend=info["modules"]["counter"]["backend"]
        def send(target,*args):
            p.stdin.write(json.dumps(dict(op="call",target=target,args=args))+"\n")
            p.stdin.flush()
            return json.loads(read()[7:])
        graph(root,cfg,edit,call,send,backend)
        request("shutdown")
        assert p.wait(timeout=15)==0
        if backend=="ftlc-native":
            compiler(HOST.with_name("rutis-ftlc"+HOST.suffix))
    finally:
        if p.poll() is None:
            p.kill()
            p.wait()


def busy_counter(root):
    """Hold a real v1 write until the host has seen a candidate."""
    from host_session import session
    src = root/"counter/plugin.cpp"
    # Short listener calls let the owner poll for reload while the first
    # native write is still pending. Later calls run the usual code.
    gate = """if (!ctx.number(ctx.state())) {
            while (!ctx.cancelled() && !ctx.number(ctx.serial("gate",ctx.list()))) {}
        }
        auto n="""
    src.write_text(src.read_text().replace("auto n=", gate))
    py = root/"welcome.py"
    py.write_text(py.read_text().replace('    class Welcome:', '''
    async def gate():
        Path(__file__).with_name("waiting").touch()
        await asyncio.sleep(.02)
        return int(Path(__file__).with_name("release").exists())
    ctx.on("gate", gate)

    class Welcome:'''))
    v2 = (root/"updates/counter-v2.cpp").read_text()
    host = subprocess.Popen([HOST, "run", "--stdio", "--wait-ready"], cwd=root, env=ENV,
                            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            encoding="utf8", errors="replace")
    _, read, request, call, _ = session(host, "counter")
    try:
        assert json.loads(read()[7:])["ok"]
        def generations():
            return {key: row["generation"] for key, row in request("inspect")["graph"].items()
                    if key in ("welcome", "counter", "audit")}
        old = generations()
        ticket = request("start", target="counter.next")
        for _ in range(500):
            if (root/"waiting").exists():
                break
            time.sleep(.01)
        assert (root/"waiting").exists(), request("result", ticket=ticket)
        src.write_text(v2)
        request("reload", refresh=["counter"], fail="counter: state busy, retry reload")
        assert generations() == old and call("audit.count") == 0
        (root/"release").touch()
        for _ in range(500):
            reply = request("result", ticket=ticket)
            if reply["done"]:
                break
            time.sleep(.01)
        assert reply == {"done": True, "value": 1}, reply
        assert call("audit.count") == 1
        src.write_text(v2.replace("ctx.save(record);", 'ctx.save(record); ctx.fail("migration rejected");'))
        request("reload", refresh=["counter"], fail="counter: migration rejected")
        assert generations() == old and call("welcome.read") == 2 and call("audit.count") == 2
        src.write_text(v2)
        request("reload", refresh=["counter"])
        new = generations()
        assert old["audit"] == new["audit"] and all(old[k] != new[k] for k in ("welcome", "counter"))
        assert call("counter.details") == {"count": 2, "label": "requests"}
        assert call("welcome.read") == 3 and call("audit.count") == 3
        request("shutdown")
        assert host.wait(timeout=15) == 0
    finally:
        if host.poll() is None:
            (root/"release").touch()
            host.kill()
            host.wait()
    assert json.loads(run("invoke", "counter.details", "[]", root/"rutis.json")) == {
        "count": 0, "label": "requests"}
    print("PASS busy counter, rejection, retry, count=3 audit=3, restart count=0", flush=True)


with tempfile.TemporaryDirectory(prefix="rutis busy ") as folder:
    busy_counter(shutil.copytree(CPP/"examples/modules", Path(folder)/"project"))


def remote_module():
    from remote import running, PORT, LISTEN, dial, service, call, until, request
    with tempfile.TemporaryDirectory(prefix="rutis remote cpp ") as tmp:
        office = Path(tmp)/"office"
        main = Path(tmp)/"main"
        office.mkdir()
        main.mkdir()
        shutil.copytree(CPP/"examples/modules/counter", office/"counter")
        doc = {"id":"office", "listen":[PORT], "runtimes":{"cpp":{}}, "rows":[LISTEN]}
        with running(office,doc) as (a,info):
            connection = dial("office","ws://"+info["listeners"]["public"]+"/rutis")
            row = {"id":"foreign", "name":"office:cpp:counter", "config":{"increment":3}}
            with running(main,{"id":"main","rows":[connection,row]}) as (b,_):
                assert service(b,"counter")["services"]["counter"]=="foreign"
                assert call(b,"counter.next")==3
                assert call(b,"counter.next")==6
                assert request(b,"inspect")["modules"]["foreign"]["backend"]=="remote"
            until(a,lambda state:"counter" not in state["services"])
        print("PASS node hosts C++ module and releases it on disconnect",flush=True)


remote_module()
with tempfile.TemporaryDirectory(prefix="rutis cpp ") as folder:
    root = Path(folder)/"project"
    shutil.copytree(CPP/"examples/modules", root)
    cfg = root/"rutis.json"
    assert len(json.loads(run("check", cfg, "--strict", "--json")))==3
    assert run("invoke", "welcome.read", "[]", cfg).strip()=="1"
    cfg.write_text(json.dumps({**json.loads(cfg.read_text()), "observability":{"mode":"metrics"}}))
    live(root)
    cfg.write_text('{"rows":[{"id":"absent","name":"cpp:absent"}]}')
    assert run("check",cfg,ok=False).strip()=="rutis-host: missing C++ module: absent"
    cfg.write_text('{"rows":[{"id":"unsafe","name":"cpp:../escape"}]}')
    assert "invalid C++ module" in run("check",cfg,ok=False)
    print("PASS resolver diagnostics")
