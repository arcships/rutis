"""A protocol-5 runtime fixture. Each request is a barrier, not a timed sleep."""
import json
import os
from pathlib import Path
import socket
import sys

s = socket.create_connection(("127.0.0.1", int(sys.argv[1].split(":")[-1])), timeout=12)
f = s.makefile("rb")
def send(frame):
    s.sendall((json.dumps(frame)+"\n").encode())

def get():
    return json.loads(f.readline())

def unpack(x):
    if x["type"]=="list":
        return [unpack(item) for item in x["value"]]
    if x["type"]=="record":
        return {k:unpack(v) for k,v in x["value"].items()}
    return x["value"]

def info(*items):
    with Path("frames").open("a", encoding="utf8") as out:
        print(*items,file=out)

s.sendall(os.environ["RUTIS_CHANNEL_TOKEN"].encode()+b"\n")
assert get()["version"]==5
send(dict(op="hello", version=5, endpoint="py", capabilities=["runtime","reentrant-sync","sync-stack"]))
seq=0
rows={}
calls=[]
released=[]
def invoke(method, *args, error=False):
    global seq
    seq+=1
    key="py:"+str(seq)
    send(dict(op="invoke", id=key, target="", method=method, path=[],args=dict(type="data",value=args)))
    while True:
        req=get()
        if req.get("id")==key:
            assert req["op"]==("throw" if error else "return"),req
            return
        answer(req)

def dispatch(row, name, mode, error=False):
    invoke("events.dispatch", dict(row=row,name=name,mode=mode,args=[]),error=error)

def answer(req):
    if req["op"]=="release":
        return
    if req["op"]=="cancel":
        info("cancel",req["id"])
        send(dict(op="ack",id=req["id"]))
        return
    key=req["id"]
    method=req["method"]
    args=unpack(req["args"])
    reply=None
    if method=="mount":
        reply={"features":["rows.v2","hosts","scopes"]}
    elif method=="rows.schema":
        reply={"provides":{"probe":{"fire":"sync","calls":"sync","late":"sync","released":"sync"}} if args[0]=="b" else {}}
    elif method=="rows.load":
        row,name,_,labels,*_=args
        rows[name]=row
        if name=="a":
            invoke("events.on",dict(id="a1",row=row,name="test",kind="any"))
            if Path("end-before-load").exists():
                invoke("rows.ended",row,"ended before load reply")
                invoke("events.on",dict(id="stale",row=row,name="test",kind="any"))
        elif name=="b":
            invoke("events.on",dict(id="b1",row=row,name="cleanup",kind="any"))
            invoke("service","probe\0"+dict(labels)["probe"],"b-service",1)
    elif method=="fire":
        if args[0]=="loading":
            pass
        elif args[0]=="hung":
            dispatch(rows["b"],"test","emit")
            invoke("rows.ended",rows["a"],"retire in flight")
        elif args[0]=="off":
            invoke("events.off",["a1"])
        else:
            invoke("rows."+args[0],rows["a"],"intentional end")
            invoke("events.on",dict(id="stale",row=rows["a"],name="test",kind="any"))
            dispatch(rows["a"],"cleanup","emit",error=True)
        for mode in ("emit","bail","serial","parallel","waterfall"):
            dispatch(rows["b"],"test",mode)
        reply=list(calls)
    elif method=="calls":
        reply=list(calls)
    elif method=="late":
        # Both an announced and a declared service arrive after A is gone.
        # Repeating B's handle must not drop the live sibling's service.
        invoke("service","ghost","old-announced",2,dict(row=rows["a"],methods={}),error=True)
        invoke("service","ghost","old-declared",3,error=True)
        invoke("service","ghost","b-service",4,dict(row=rows["a"],methods={}),error=True)
    elif method=="release":
        released.append(args[0])
    elif method=="released":
        reply=list(released)
    elif method=="events.call":
        if args[0]["listener"]=="a1" and args[0]["mode"]=="emit":
            assert req.get("awaited") is False
            info("started",key)
            return
        calls.append(args[0]["listener"])
    elif method=="rows.unload":
        if args[0]==rows.get("a") and "b" in rows:
            dispatch(args[0],"cleanup","serial")
            invoke("events.on",dict(id="late",row=args[0],name="test",kind="any"))
            info("cleanup",*calls)
    elif method not in ("dispose","release","hosts.provide","hosts.withdraw"):
        raise AssertionError(req)
    send(dict(op="return",id=key,value=dict(type="data",value=reply)))
    if method=="rows.unload" and args[0]==rows.get("a") and "b" in rows:
        dispatch(args[0],"cleanup","emit",error=True)
        info("expired")

while True:
    r=get()
    answer(r)
    if r.get("method")=="dispose":
        break
