"""Deterministic offer reordering, handshake and lost-reply cases on loopback."""
from contextlib import contextmanager
import json
from pathlib import Path
import tempfile
from threading import Event,Thread
import time
from websockets.sync.client import connect
from websockets.sync.server import serve
from websockets.exceptions import ConnectionClosed,InvalidStatus
from remote import PY,TOKEN,PORT,LISTEN,dial,hello,project,running,service,until,request,receive,call

def inbound(url,version=5):
    return connect(url,subprotocols=["rutis."+str(version)],proxy=None,
                   additional_headers={"Authorization":"Bearer "+TOKEN},close_timeout=.5)

def send(ws,obj): ws.send(json.dumps(obj))
def recv(ws): return json.loads(ws.recv(timeout=5))
def reply(ws,frame,value=None):
    send(ws,{"op":"return","id":frame["id"],"value":{"type":"data","value":value}})

@contextmanager
def server(handler):
    with serve(handler,"127.0.0.1",0,subprotocols=["rutis.5"],close_timeout=.5) as srv:
        thread=Thread(target=srv.serve_forever)
        thread.start()
        try: yield "ws://127.0.0.1:"+str(srv.socket.getsockname()[1])+"/rutis"
        finally:
            srv.shutdown()
            thread.join(timeout=5)
            assert not thread.is_alive()

def reorder(root):
    w=project(root,"order")
    with running(w,{"id":"hub","listen":[PORT],"rows":[LISTEN]}) as (p,info):
        url="ws://"+info["listeners"]["public"]+"/rutis"
        for version in (2,4):
            try:
                with inbound(url,version): raise AssertionError("negotiated an old protocol")
            except InvalidStatus as e:
                assert e.response.status_code==426
            with inbound(url) as ws:
                send(ws,dict(hello("watch"),version=version))
                assert recv(ws)["version"]==5
                try:
                    recv(ws)
                    raise AssertionError("old hello loaded")
                except ConnectionClosed: pass
            assert request(p,"inspect")["resources"]["links"]==0
        with inbound(url) as ws:
            send(ws,dict(hello("watch"),capabilities=["node","chunked","value-map"]))
            assert recv(ws)["version"]==5
            own=recv(ws)
            assert own["method"]=="link.offers"
            reply(ws,own)
            seq=0
            def invoke(method,arg):
                nonlocal seq
                seq+=1
                key="watch:"+str(seq)
                send(ws,{"op":"invoke","target":"","method":method,"path":[],"id":key,
                         "args":{"type":"data","value":[arg]}})
                answer=recv(ws)
                assert answer["id"]==key and answer["op"]=="return",answer
            def count(n):
                resources=request(p,"inspect")["resources"]
                assert resources["listeners"]==n,resources
            def offer(version,epoch):
                invoke("link.offers",{"version":version,"families":["events"] if epoch else [],
                                       "since":{"events":epoch} if epoch else {}})
            def on(key):
                invoke("events.on",{"name":"display","id":key,"kind":"sync","plugin":"test"})
            on("3.1")
            count(1)
            offer(1,1)
            count(1)
            on("1.1")
            count(1)
            offer(2,None)
            count(1)
            offer(3,3)
            on("3.2")
            on("3.2")
            count(2)
            on("4.1")
            count(1)
            offer(4,None)
            count(1)
            offer(5,4)
            offer(4,3)
            count(1)
            offer(6,None)
            on("4.3")
            count(0)
            on("legacy")
            on("9.1")
            offer(7,9)
            count(2)
            invoke("events.off",["9.1","legacy"])
            count(0)
        until(p,lambda s:not s["connections"]["devices"]["peers"])
        r=request(p,"inspect")["resources"]
        assert all(not r[key] for key in ("sessions","links","listeners","wire_pending","references","waits")),r
    print("PASS epochs, delayed offers, withdrawals, stale announcements and protocol 2/4 inbound",flush=True)

def legacy(root,version):
    w=project(root,"legacy"+str(version))
    connections=[]
    def respond(ws):
        connections.append(recv(ws))
        send(ws,dict(hello("office"),version=version))
        try: connections.append(recv(ws))
        except ConnectionClosed: pass
    with server(respond) as url,running(w,{"id":"main","rows":[dial("office",url)]}) as (p,info):
        status=until(p,lambda s:s["connections"]["office"]["state"]=="stopped")
        error=status["connections"]["office"]["error"]
        assert "protocol 5" in error and str(version) in error and "upgrade" in error,error
        assert len(connections)==1 and connections[0]["version"]==5,connections
    print("PASS outbound old hello",version,"no mount or retry",flush=True)

COUNTER="""from rutis import define_plugin
from pathlib import Path
def apply(ctx,config):
    class S:
        def write(self,arg):
            with open('counter','a') as out: out.write(arg+'\\n')
            return self.read()
        def read(self): return Path('counter').read_text().splitlines()
    ctx.provide("counter",S())
plugin=define_plugin(apply,provides={"counter":{"read":"sync","write":"sync"}})
"""

def drop_reply(root):
    a,b=project(root,"provider"),project(root,"consumer")
    (a/"counter.py").write_text(COUNTER)
    dropped=Event()
    errors=[]
    connections=[]
    with running(a,{"id":"office","listen":[PORT],"runtimes":PY,"rows":[LISTEN,{"id":"c","name":"py:counter"}]}) as (provider,info):
        url="ws://"+info["listeners"]["public"]+"/rutis"
        def proxy(client):
            try:
                with inbound(url) as far:
                    connections.append(1)
                    hold=set()
                    def forward():
                        try:
                            for message in client:
                                frame=json.loads(message)
                                if frame["op"]=="call" and "one-shot" in message: hold.add(frame["id"])
                                far.send(message)
                        except ConnectionClosed: pass
                        finally: far.close()
                    t=Thread(target=forward)
                    t.start()
                    try:
                        for message in far:
                            frame=json.loads(message)
                            if frame["op"]=="return" and frame.get("id") in hold and not dropped.is_set():
                                assert (a/"counter").read_text().splitlines()==["one-shot"]
                                dropped.set()
                                break
                            client.send(message)
                    finally:
                        client.close()
                        far.close()
                        t.join(timeout=6)
                        assert not t.is_alive()
            except ConnectionClosed: pass
            except Exception as e: errors.append(str(e))
        with server(proxy) as endpoint,running(b,{"id":"main","rows":[dial("office",endpoint)]}) as (p,_):
            first=service(p,"counter")
            generation=first["rows"][first["services"]["counter"]]["generation"]
            failure=request(p,"call",target="counter.write",args=["one-shot"],ok=False)
            assert dropped.is_set() and ("connection" in failure.lower() or "peer" in failure.lower()),failure
            until(p,lambda s:"counter" in s["services"] and s["rows"][s["services"]["counter"]]["generation"]!=generation)
            assert len(connections)==2 and not errors,(connections,errors)
            assert call(p,"counter.read")==["one-shot"] and call(provider,"counter.read")==["one-shot"]
            assert request(p,"call",target="counter.write",args=["fresh"])==["one-shot","fresh"]
            resources=request(p,"inspect")["resources"]
            assert resources["waits"]==resources["wire_calls"]==0,resources
        assert not errors,errors
    print("PASS provider committed before reply loss, single failure, no replay, new generation usable",flush=True)

def history(root):
    """Send old frames after revocation, then reuse the logical name with a fresh wire key."""
    path=project(root,"history")
    (path/"probe.py").write_text("""
from rutis import define_plugin
def apply(ctx,cfg):
    def mark(what):
        with open("steps","a") as f: print(what,cfg["n"],file=f)
    mark("start")
    ctx.effect(lambda:mark("stop"))
plugin=define_plugin(apply,config={"type":"object","properties":{"n":{"type":"integer"}}})
""")
    def steps():
        return (path/"steps").read_text().splitlines() if (path/"steps").exists() else []
    doc={"id":"hub","runtimes":PY,"listen":[PORT],"rows":[LISTEN]}
    with running(path,doc) as (p,info):
        url="ws://"+info["listeners"]["public"]+"/rutis"
        with inbound(url) as ws:
            send(ws,dict(hello("watch"),capabilities=["node","chunked","value-map"]))
            assert recv(ws)["version"]==5
            reply(ws,recv(ws))
            seq=0
            def invoke(method,args,fail=False,typed=False):
                nonlocal seq
                seq+=1
                key="watch:"+str(seq)
                send(ws,{"op":"invoke","target":"","method":method,"path":[],"id":key,
                         "args":args if typed else {"type":"data","value":args}})
                while True:
                    answer=recv(ws)
                    if answer["op"]=="release": continue
                    if answer["op"]=="invoke":
                        assert answer["method"]!="services.announce",answer
                        reply(ws,answer)
                        continue
                    assert answer["id"]==key and answer["op"]==("throw" if fail else "return"),answer
                    return answer
            def announce(version):
                fields={k:{"type":"data","value":v} for k,v in
                        dict(version=version,name="epoch",plugin="provider",shape={"get":"sync"}).items()}
                fields["service"]={"type":"reference","value":{"id":version,"kind":"object","home":False,"origin":[]}}
                invoke("services.announce",{"type":"list","value":[{"type":"record","value":fields}]},typed=True)
            invoke("link.offers",[{"version":1,"families":["services"],"since":{"services":1}}])
            announce(2)
            service(p,"epoch")
            invoke("services.withdraw",[{"name":"epoch","version":4}])
            until(p,lambda s:"epoch" not in s["services"])
            announce(3)
            invoke("services.withdraw",[{"name":"epoch","version":2}])
            assert "epoch" not in request(p,"status")["services"]
            announce(5)
            service(p,"epoch")
            invoke("services.withdraw",[{"name":"epoch","version":4}])
            assert "epoch" in request(p,"status")["services"]
            invoke("services.withdraw",[{"name":"epoch","version":6}])
            until(p,lambda s:"epoch" not in s["services"])
            print("PASS stale announcement and withdrawal preserve the latest service epoch",flush=True)
            invoke("rows.schema",["missing:probe"],fail=True)
            invoke("rows.load",["bad","missing:probe",{}],fail=True)
            invoke("rows.update",["unknown",{}],fail=True)
            invoke("rows.unload",["old"])
            invoke("rows.schema",["py:probe"])
            def load(key,n,fail=False):
                invoke("rows.load",[key,"py:probe",{"n":n},[],[],[],{"id":"same"}],fail=fail)
            load("old",1,True)
            assert not steps(),steps()
            load("current",2)
            load("current",2,True)
            invoke("rows.update",["current",{"n":"bad"}],fail=True)
            assert steps()==["start 2"],steps()
            invoke("rows.unload",["current"])
            load("fresh",3)
            invoke("rows.unload",["current"])
            invoke("rows.update",["current",{"n":4}],fail=True)
            assert steps()==["start 2","stop 2","start 3"],steps()
        until(p,lambda s:not s["connections"]["devices"]["peers"])
        assert steps()==["start 2","stop 2","start 3","stop 3"],steps()
        print("PASS describe load update unload late key and disconnect cleanup",flush=True)


if __name__=="__main__":
    with tempfile.TemporaryDirectory(prefix="rutis node faults ") as tmp:
        root=Path(tmp)
        reorder(root)
        history(root)
        for version in (2,4): legacy(root,version)
        drop_reply(root)
