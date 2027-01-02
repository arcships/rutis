"""Protocol 5 integration with real host processes and unmodified SDKs."""
import json
import os
import secrets
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from contextlib import contextmanager
from pathlib import Path

from host import HOST, ROOT, ENV, receive, request, CLOCK, READER, NODE

TOKEN = secrets.token_hex(32)
ENV.update({f"RUTIS_TOKEN_{name}": TOKEN for name in ("OFFICE", "MAIN", "GPU", "DEVICES", "HUB")})
ENV["PYTHONPATH"] = os.pathsep.join([str(ROOT / "python/rutis"), ENV.get("PYTHONPATH", "")])
PY = {"py": {"python": sys.executable}}
PORT = {"name": "public", "address": "127.0.0.1:0"}
LISTEN = {"id": "devices", "name": "rutis-host/listen", "config": {"listener": "public"}}
PROVIDER = {"id": "provider", "name": "py:clock_plugin", "config": {"time": 42}}
CLIENT = {"id": "client", "name": "py:reader"}
EXTRA = """
from rutis import define_plugin
def apply(ctx, config):
    if config["n"]==17:
        assert ctx.use("clock").now()==42, "remote row inject"
    class Echo:
        def number(self): return config['n']
        async def ping(self): return await ctx.serial('time')
    ctx.provide('echo', Echo())
    if config['n']==13: raise ValueError("rejected remote candidate")
    ctx.on('pong',lambda: 'main')
plugin=define_plugin(apply, config={'type':'object','properties':{'n':{'type':'integer'}}})
"""

def dial(row, address):
    return {"id": row, "name": "rutis-host/dial", "config": {"address": address}}

def project(root, name):
    path=root/name
    path.mkdir()
    for module,source in [("clock_plugin",CLOCK),("reader",READER),("extra",EXTRA)]:
        (path/(module+".py")).write_text(source,encoding="utf8")
    return path

@contextmanager
def running(path, doc, **env):
    (path/"rutis.json").write_text(json.dumps(doc))
    p=subprocess.Popen([HOST,"run","rutis.json","--stdio"],cwd=path,env=dict(ENV,**env),
                       stdin=subprocess.PIPE,stdout=subprocess.PIPE,text=True)
    try:
        reply=receive(p)
        assert reply["ok"],reply
        yield p,reply["value"]
        request(p,"shutdown")
        assert p.wait(timeout=12)==0
    finally:
        if p.poll() is None:
            p.kill()
            p.wait()
        p.stdin.close()
        p.stdout.close()

def until(p,condition,seconds=8):
    end=time.monotonic()+seconds
    while True:
        state=request(p,"status")
        if condition(state): return state
        assert time.monotonic()<end,state
        time.sleep(.025)

def service(p,name):
    return until(p,lambda state:name in state["services"])

def call(p,method):
    return request(p,"call",target=method,args=[])

# guarantee: events/node-links
def node_links(root, secure=False):
    office=project(root,"office")
    main=project(root,"main")
    port=PORT.copy()
    opts={}
    if secure:
        key,cert=office/"key.pem",office/"cert.pem"
        subprocess.run(["openssl","req","-x509","-newkey","rsa:2048","-nodes","-days","1","-keyout",key,
                        "-out",cert,"-subj","/CN=localhost","-addext","subjectAltName=IP:127.0.0.1"],
                       check=True,stderr=subprocess.PIPE)
        port.update(cert="cert.pem",key="key.pem")
        opts={"RUTIS_CA":str(cert)}
    settings={"id":"office","listen":[port],"runtimes":PY,"rows":[LISTEN,PROVIDER]}
    with running(office,settings) as (a,info):
        endpoint=info["listeners"]["public"]
        uri=("wss://" if secure else "ws://")+endpoint+"/rutis"
        connection=dial("office",uri)
        doc={"id":"main","runtimes":PY,"rows":[CLIENT,connection,{"id":"echo","name":"py:extra","config":{"n":9}}]}
        with running(main,doc,**opts) as (b,_):
            service(b,"reader")
            service(a,"echo")
            assert call(b,"reader.now")==42
            assert call(a,"echo.number")==9
            ticket=request(a,"start",target="echo.number")
            for _ in range(200):
                result=request(a,"result",ticket=ticket)
                if result["done"]: break
                time.sleep(.01)
            assert result=={"done":True,"value":9},result
            until(b,lambda state:state["connections"]["office"]["state"]=="connected")
            assert call(b,"reader.event")==42
            assert call(b,"reader.waterfall")=="clock(ok)"
            doc["rows"].remove(connection)
            (main/"rutis.json").write_text(json.dumps(doc))
            request(b,"reload")
            until(a,lambda state:"echo" not in state["services"])
            assert "reader" not in request(b,"status")["services"]
            doc["rows"].append(connection)
            (main/"rutis.json").write_text(json.dumps(doc))
            request(b,"reload")
            service(b,"reader")
            assert call(b,"reader.now")==42
        until(a,lambda state:"echo" not in state["services"])
        # Resolve a row on the other kernel using its local Python adapter.
        foreign={"id":"foreign","name":"office:py:extra","inject":["clock"],"config":{"n":17}}
        hosted={"id":"main","rows":[connection,foreign]}
        with running(main,hosted,**opts) as (b,_):
            assert service(b,"echo")["services"]["echo"]=="foreign"
            assert call(b,"echo.number")==17
            assert call(b,"echo.ping")==42
            foreign["config"]["n"]=13
            (main/"rutis.json").write_text(json.dumps(hosted))
            error=request(b,"reload",ok=False)
            assert "rejected remote candidate" in error,error
            assert call(b,"echo.number")==17
            foreign["config"]["n"]=18
            (main/"rutis.json").write_text(json.dumps(hosted))
            request(b,"reload")
            assert call(b,"echo.number")==18
        until(a,lambda state:"echo" not in state["services"])
    print("PASS node_links", "wss" if secure else "ws",flush=True)

# guarantee: loader/remote-runtime-lease
def runtime_lease(root):
    gpu=project(root,"gpu")
    main=project(root,"controller")
    p=subprocess.Popen([sys.executable,"-B","-m","rutis","listen:ws://127.0.0.1:0/rutis","--id","gpu","--peer","main",str(gpu)],
                       cwd=gpu,env=dict(ENV,RUTIS_TOKEN=TOKEN),stderr=subprocess.PIPE,text=True)
    try:
        line=p.stderr.readline().strip()
        assert "listening on" in line,(line,p.stderr.readline())
        address=line.split()[-1]
        if not address.startswith("ws:"): address="ws://"+address+"/rutis"
        doc={"id":"main","runtimes":PY,"rows":[dial("gpu",address),dict(PROVIDER,name="gpu:clock_plugin"),CLIENT,
            {"id":"missing","name":"gpu:no_such_plugin"}]}
        with running(main,doc) as (b,_):
            state=service(b,"reader")
            assert state["rows"]["missing"]["state"]=="failed"
            assert call(b,"reader.now")==42
            assert call(b,"reader.event")==42
            # A second, authenticated controller takes over the SDK lease.
            # The first one must lose every service and must not replay calls.
            from websockets.sync.client import connect
            with connect(address, subprotocols=["rutis.5"], proxy=None,
                         additional_headers={"Authorization":"Bearer "+TOKEN}) as replacement:
                replacement.send(json.dumps(hello("main")))
                assert json.loads(replacement.recv(timeout=3))["endpoint"]=="gpu"
                until(b,lambda state:"clock" not in state["services"] and "reader" not in state["services"])
            service(b,"reader")
            assert call(b,"reader.now")==42
            p.terminate()
            p.wait(timeout=6)
            until(b,lambda state:"clock" not in state["services"] and "reader" not in state["services"])
    finally:
        if p.poll() is None:
            p.kill()
            p.wait()
        p.stderr.close()
    print("PASS runtime_lease",flush=True)

def relay_and_conflict(root):
    # B -> A -> C. Do not reflect a service back over the same link or
    # forward a private scope. The later provider loses only on that side.
    a,b,c=(project(root,n) for n in ("hub","first","second"))
    private={"id":"private","name":"py:extra","config":{"n":1},"isolate":{"echo":True}}
    with running(a,{"id":"hub","listen":[PORT],"rows":[LISTEN]}) as (hub,info):
        route=dial("hub","ws://"+info["listeners"]["public"]+"/rutis")
        with running(b,{"id":"first","runtimes":PY,"rows":[route,PROVIDER,private]}) as (first,_):
            assert service(hub,"clock")["services"]["clock"]=="first:provider"
            with running(c,{"id":"second","runtimes":PY,"rows":[route,CLIENT]}) as (second,_):
                state=service(second,"reader")
                assert state["services"]["clock"]=="hub:first:provider" and "echo" not in state["services"]
                assert call(second,"reader.now")==42
                assert "first:provider" not in request(first,"status")["rows"]
            with running(c,{"id":"second","runtimes":PY,"rows":[route,dict(PROVIDER,config={"time":11})]}) as (second,_):
                until(second,lambda st:st["rows"].get("hub:first:provider",{}).get("state")=="failed")
                assert call(second,"clock.now")==11 and call(hub,"clock.now")==42
        until(hub,lambda st:"clock" not in st["services"])
    print("PASS relay_and_conflict",flush=True)

def invalid_configs(root):
    work=project(root,"invalid")
    for doc in [
        {"rows":[dial("hub","ws://192.0.2.1/rutis")]},
        {"rows":[dial("hub","wss://user:pass@example.org/rutis")]},
        {"listen":[dict(PORT,address="0.0.0.0:0")],"rows":[LISTEN]},
        {"listen":[dict(PORT,cert="missing.pem")],"rows":[LISTEN]},
        {"rows":[LISTEN]},
    ]:
        (work/"rutis.json").write_text(json.dumps(doc))
        run=subprocess.run([HOST,"check"],cwd=work,env=ENV,capture_output=True,text=True,timeout=12)
        assert run.returncode==1 and TOKEN not in run.stderr,run
    print("PASS invalid_configs",flush=True)

def sdk_links(root):
    for language in ("go","node"):
        path=project(root,language)
        cwd=path
        if language=="go":
            if not shutil.which("go") or not (ROOT/"go/rutis/go.mod").is_file():
                print("SKIP remote Go (missing SDK)")
                continue
            program=path/("weather.exe" if os.name=="nt" else "weather")
            subprocess.run(["go","build","-o",program,"./internal/fixtures/weather"],
                           cwd=ROOT/"go/rutis",check=True,timeout=120)
            cmd=[program]
            anchor="."
            entry="weather"
        else:
            cwd=ROOT/"node/rutis-runtime"
            if not shutil.which("node") or not (cwd/"node_modules/tsx").is_dir():
                print("SKIP remote Node (missing SDK)")
                continue
            (path/"package.json").write_text('{"type":"module"}')
            (path/"reader.mjs").write_text(NODE.replace("SDK",(ROOT/"node/rutis/src/index.mjs").as_uri()))
            cmd=["node","--import","tsx","src/runner.mjs"]
            anchor=str(path/"package.json")
            entry="./reader.mjs"
        p=subprocess.Popen([*cmd,"listen:ws://127.0.0.1:0/rutis","--id","gpu","--peer","main",anchor],
                           cwd=cwd,env=dict(ENV,RUTIS_TOKEN=TOKEN),stderr=subprocess.PIPE,text=True)
        try:
            for line in p.stderr:
                if "listening on" in line: break
                print(line,file=sys.stderr)
            else: raise AssertionError("runtime failed to listen")
            address=line.strip().split()[-1]
            if not address.startswith("ws:"): address="ws://"+address+"/rutis"
            doc={"id":"main","runtimes":PY,"rows":[dial("gpu",address),PROVIDER,
                     {"id":"sdk","name":"gpu:"+entry}]}
            with running(path,doc) as (b,_):
                if language=="go":
                    service(b,"weather")
                    assert call(b,"weather.today")=="Oslo at 42"
                    assert call(b,"weather.later")=="Oslo later"
                else:
                    service(b,"reader")
                    assert call(b,"reader.now")==42
                    assert call(b,"reader.event")==42
        finally:
            if p.poll() is None:
                p.terminate()
                p.wait(timeout=6)
            p.stderr.close()
        print("PASS remote",language,flush=True)

def hello(name):
    return {"op":"hello","endpoint":name,"version":5,
            "implementation":{"name":"rutis-remote-test","version":"1.0"},
            "capabilities":["reentrant-sync","chunked"]}

def devices(root):
    from websockets.sync.client import connect
    from websockets.exceptions import InvalidStatus, ConnectionClosed
    path=project(root,"devices")
    with running(path,{"id":"hub","listen":[PORT],"rows":[LISTEN]}) as (host,info):
        address=info["listeners"]["public"]
        def inbound(token=TOKEN,protocol="rutis.5"):
            return connect("ws://"+address+"/rutis",subprotocols=[protocol],proxy=None,
                           additional_headers={"Authorization":"Bearer "+token},close_timeout=.4)
        def device(name):
            ws=inbound()
            ws.send(json.dumps(hello(name)))
            assert json.loads(ws.recv(timeout=3))["endpoint"]=="hub"
            offer=json.loads(ws.recv(timeout=3))
            assert offer["method"]=="link.offers"
            ws.send(json.dumps({"op":"return","id":offer["id"],"value":{"type":"undefined"}}))
            return ws
        def peers(n):
            return until(host,lambda state:len(state["connections"]["devices"]["peers"])==n)
        # An idle pre-upgrade socket must not block other peers.
        with socket.create_connection(("127.0.0.1",int(address.split(":")[-1]))) as slow:
            for token,protocol,status in [(TOKEN+"x","rutis.5",403),(TOKEN,"rutis.4",426)]:
                try:
                    with inbound(token,protocol):
                        raise AssertionError("invalid handshake accepted")
                except InvalidStatus as e:
                    assert e.response.status_code==status
            with device("watch") as old,device("pad") as pad:
                peers(2)
                with device("watch") as new:
                    try:
                        old.recv(timeout=2)
                        raise AssertionError("old owner still in use")
                    except ConnectionClosed as error:
                        assert error.rcvd and error.rcvd.code==4002,error
                    peers(2)
                    def announce(seq,version,withdraw=False):
                        kind="services.withdraw" if withdraw else "services.announce"
                        fields={"name":{"type":"data","value":"sensor"},
                                "version":{"type":"data","value":version}}
                        if not withdraw:
                            fields.update(plugin={"type":"data","value":"meter"},
                                shape={"type":"data","value":{"get":"sync"}},
                                service={"type":"record","value":{"get":{"type":"reference",
                                    "value":{"home":False,"origin":[],"id":seq,"kind":"function"}}}})
                        new.send(json.dumps({"op":"invoke","id":"watch:"+str(seq),"path":[],"target":"",
                            "method":kind,"args":{"type":"list","value":[{"type":"record","value":fields}]}}))
                        while True:
                            reply=json.loads(new.recv(timeout=3))
                            if reply["op"]=="release": continue
                            assert reply["op"]=="return",reply
                            break
                    # An app's own listeners and event sends have no row.
                    def control(ws,ident,method,record):
                        ws.send(json.dumps({"op":"invoke","id":ident,"path":[],"target":"","method":method,
                                  "args":{"type":"data","value":[record]}}))
                    control(pad,"pad:1","events.on",{"id":"1","plugin":"display","kind":"sync","name":"show"})
                    assert json.loads(pad.recv(timeout=3))["op"]=="return"
                    control(new,"watch:1","events.dispatch",{"name":"show","mode":"serial","args":[9]})
                    event=json.loads(pad.recv(timeout=3))
                    assert event["method"]=="events.call"
                    pad.send(json.dumps({"op":"return","id":event["id"],"value":{"type":"data","value":7}}))
                    assert json.loads(new.recv(timeout=3))["value"]["value"]==7
                    announce(2,2)
                    state=service(host,"sensor")
                    assert state["services"]["sensor"]=="watch:meter"
                    announce(3,1,True)
                    assert "sensor" in request(host,"status")["services"]
                    host.stdin.write(json.dumps({"op":"call","target":"sensor.get","args":[]})+"\n")
                    host.stdin.flush()
                    invoke=json.loads(new.recv(timeout=3))
                    assert invoke["op"]=="call" and invoke["reference"]==2,invoke
                    new.send(json.dumps({"op":"return","id":invoke["id"],"value":{"type":"data","value":42}}))
                    assert receive(host)=={"ok":True,"value":42}
                    announce(4,3,True)
                    announce(5,2)
                    assert "sensor" not in request(host,"status")["services"]
                    announce(6,4)
                    service(host,"sensor")
                    host.stdin.write(json.dumps({"op":"call","target":"sensor.get","args":[]})+"\n")
                    host.stdin.flush()
                    while True:
                        frame=json.loads(new.recv(timeout=3))
                        if frame["op"]!="release": break
                    assert frame["op"]=="call" and frame["reference"]==6
                    new.close()
                    failed=receive(host)
                    assert not failed["ok"],failed
                assert "sensor" not in peers(1)["services"]
            peers(0)
    print("PASS devices",flush=True)

if __name__=="__main__":
    with tempfile.TemporaryDirectory(prefix="rutis remote ") as d:
        root=Path(d)
        invalid_configs(root)
        node_links(root)
        relay_and_conflict(root)
        sdk_links(root)
        if shutil.which("openssl"):
            tls=root/"tls"
            tls.mkdir()
            node_links(tls,True)
        try:
            import websockets
        except ImportError:
            print("SKIP remote Python SDK (requires websockets >=15)")
        else:
            runtime_lease(root)
            devices(root)
