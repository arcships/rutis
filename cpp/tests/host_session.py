"""Drive the host's stdio protocol with bounded reads from a single pump."""
import json
from queue import Queue
import threading


def session(p, service):
    lines=Queue()
    def pump():
        for line in p.stdout:
            lines.put(line.strip())
        lines.put(None)
    threading.Thread(target=pump,daemon=True).start()

    def read(prefix="rutis> "):
        while True:
            line=lines.get(timeout=35)
            assert line is not None, ("dev exited",p.poll())
            if line.startswith(prefix):
                return line
            print(line,flush=True)
            assert not line.startswith("rutis-host:"),line

    def request(op,fail=None,**kw):
        p.stdin.write(json.dumps(dict(op=op,**kw))+"\n")
        p.stdin.flush()
        reply=json.loads(read()[7:])
        if fail:
            assert not reply["ok"] and fail in reply["error"],reply
        else:
            assert reply["ok"],reply
            return reply["value"]

    def call(name,*args,fail=None):
        return request("call",fail,target=name,args=args)

    def generation():
        return request("inspect")["graph"][service]["generation"]

    return lines,read,request,call,generation
