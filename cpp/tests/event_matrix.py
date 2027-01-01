"""Replay events.expected.json on the real C++ host. No Rust build is required."""
from __future__ import annotations
import argparse
import hashlib
import json
import os
from pathlib import Path
import queue
import secrets
import signal
import subprocess as sp
import sys
import tempfile
import threading

SCALE=max(1,int(os.getenv("RUTIS_TEST_TIME_SCALE","1")))
ROOT = Path(__file__).resolve().parents[2]
SPEC = ROOT/"crates/rutis-bridge/src/runtime/testing/events.expected.json"
CASES = json.loads(SPEC.read_bytes())["cases"]
NODE, BUN = ROOT/"node/rutis-runtime", ROOT/"bun/rutis-bun"
PY = ROOT/"python/rutis/tests/fixtures"
ENV = dict(os.environ, RUTIS_PYTHON_PATH=str(ROOT/"python/rutis"), PYTHONDONTWRITEBYTECODE="1",
           PYTHONPATH=os.pathsep.join((str(ROOT/"python/rutis"), str(PY), os.environ.get("PYTHONPATH",""))))
GROUPS = {"t1":"tenant", "t2":"other", "s1":"session"}
COMPILED = {"go","swift","kotlin"}
JS = {"node","node-leaf","bun"}


def adapter(lang, work):
    if lang=="python":
        return dict(lang="py",settings={"python":sys.executable,"project":str(PY)})
    if lang in JS:
        return dict(lang="bun" if lang=="bun" else "node",settings={"runtime":str(BUN if lang=="bun" else NODE)})
    if lang=="go":
        binary=work/("events.exe" if os.name=="nt" else "events")
        if not binary.exists():
            sp.run(["go","build","-o",binary,"./internal/fixtures/runtime"],cwd=ROOT/"go/rutis",check=True,timeout=210)
        return {"command":[str(binary)]}
    return {"command":json.loads(os.environ["RUTIS_"+lang.upper()+"_EVENTS"])}


def entry(lang, emitter=None):
    suffix="-"+emitter if emitter else ""
    if lang=="python": return "conformance_events"+suffix.replace("-","_")
    base="conformance-events"
    if lang=="node": return (NODE/"test/fixtures"/(base+suffix)/"index.mjs").as_uri()
    if lang=="node-leaf": return (NODE/"test/fixtures"/(base+"-leaf"+suffix+".mjs")).as_uri()
    if lang=="bun": return (BUN/"test/fixtures"/(base+suffix+".ts")).as_uri()
    return base


def matching(case, x, y):
    languages={"X":x,"Y":y,"host":"rust","node":"node"}
    positions={"X":"X","Y":"Y","e":"X","f":"Y"}
    positions.update((p["label"],p["at"]) for p in case["listeners"])
    for step in case["steps"]:
        for action in step.get("concurrent",[step]):
            if "emit" in action and action["emit"]["from"]!="host":
                spec=action["emit"]
                positions[spec.get("row","e")]=spec["from"]
    def match(rule):
        for key, choices in rule.items():
            if key=="why": continue
            here=positions.get(key)
            if here is None or not any(languages[here]==v or v.startswith("@") and positions.get(v[1:])==here or
                       v.startswith("!@") and positions.get(v[2:])!=here for v in choices):
                return False
        return True
    return (not case.get("only") or all(map(match,case["only"]))) and not any(map(match,case.get("except",[])))


def normalize(value):
    if isinstance(value,list): return list(map(normalize,value))
    if not isinstance(value,dict): return value
    if set(value)=={"type","value"}:
        return normalize({"$"+value["type"]:value["value"]})
    if set(value)=={"$set"}: return {"$set":sorted(normalize(value["$set"]),key=json.dumps)}
    return {k:normalize(v) for k,v in value.items()}


def ordered(actual, expected):
    stream=iter(actual)
    return all(any(item==value for item in stream) for value in expected)


class World:
    def __init__(self, binary, work, x, y, peer=None):
        self.lang={"X":x,"Y":y}
        self.folder=work
        adapters={key.lower():adapter(lang,work) for key,lang in self.lang.items()}
        (work/"package.json").write_text("{}",encoding="utf-8")
        self.errors=work/(x+"-"+y+".log")
        self.side=None
        self.peer=peer
        self.token=secrets.token_hex(32)
        self.env=dict(ENV,RUTIS_TOKEN_SIDE=self.token,RUTIS_TOKEN_DEVICES=self.token)
        self.pending=None
        self.timed_out=False
        self.frames=queue.Queue()
        with self.errors.open("wb") as err:
            self.proc=sp.Popen([binary],cwd=work,env=self.env,stdin=sp.PIPE,stdout=sp.PIPE,stderr=err,
                               text=True,encoding="utf-8",bufsize=1)
        def receive():
            for line in self.proc.stdout: self.frames.put(line)
            self.frames.put(None)
        self.thread=threading.Thread(target=receive,daemon=True)
        self.thread.start()
        try:
            self.req("start",timeScale=SCALE,adapters=adapters,doc={"id":"main","rows":[]})
            self.static=[]
            if self.peer: self.connect()
            for at,lang in self.lang.items():
                for suffix in ([None] if lang in COMPILED else [None,"e" if at=="X" else "f"]):
                    ident="warm-"+at.lower()+(suffix or "")
                    self.static.append(("root",dict(id=ident,name=at.lower()+":"+entry(lang,suffix),
                                                   isolate={"emitter-"+suffix:True} if suffix else {},
                                                   config={"label":ident,"name":"never","kind":"sync","log":"label",
                                                           "does":{"returns":None}})))
            self.rows={}
            self.sync()
            for key,group in GROUPS.items():
                self.req("open",id=key,group=group,parent="t1" if key=="s1" else "")
            state=self.req("status")
            self.baseline=self.req("inspect")["resources"]["listeners"]
            assert len(state["runtimes"])==2 and all(s["state"]=="running" for s in state["rows"].values()), state
        except BaseException:
            self.close()
            raise

    def connect(self):
        here=self.folder/"side"
        here.mkdir(exist_ok=True)
        document={"id":"side","runtimes":{"py":{"python":sys.executable,"project":str(PY)}},
                  "listen":[{"name":"public","address":"127.0.0.1:0"}],
                  "rows":[{"id":"devices","name":"rutis-host/listen","config":{"listener":"public"}}]}
        (here/"rutis.json").write_text(json.dumps(document),encoding="utf-8")
        with (here/"peer.log").open("ab") as err:
            self.side=sp.Popen([self.peer,"run","rutis.json","--stdio"],cwd=here,env=self.env,
                               stdin=sp.PIPE,stdout=sp.PIPE,stderr=err,text=True,encoding="utf-8")
        line=next((line for line in self.side.stdout if line.startswith("rutis> ")),None)
        assert line,"peer failed to start"
        reply=json.loads(line[7:])
        assert reply["ok"],reply
        addr=reply["value"]["listeners"]["public"]
        self.static.append(("root",dict(id="side",name="rutis-host/dial",config={"address":"ws://"+addr+"/rutis"})))

    def stop_peer(self):
        if self.side is None: return
        try:
            if self.side.poll() is None:
                self.side.communicate('{"op":"shutdown"}\n',timeout=10*SCALE)
                assert self.side.returncode==0,self.side.returncode
        finally:
            if self.side.poll() is None:
                self.side.kill()
                self.side.wait()
            self.side.stdin.close()
            self.side.stdout.close()

    def req(self,op,*,raw=False,**args):
        self.proc.stdin.write(json.dumps({"op":op,**args},ensure_ascii=False)+"\n")
        self.proc.stdin.flush()
        while True:
            try: line=self.frames.get(timeout=18*SCALE)
            except queue.Empty:
                # The protocol is in order. A late frame cannot acknowledge
                # stop, so do not send another request after a timeout.
                self.timed_out=True
                raise TimeoutError(f"{op} in {self.lang}") from None
            if not line: raise RuntimeError("event host exited")
            value=json.loads(line)
            if "started" not in value: break
            assert self.pending and self.pending[0]==value["started"],(value,self.pending)
            self.kill(self.pending[1])
            self.pending=None
        if raw: return value
        if "error" in value: raise ValueError(value["error"])
        return value["ok"]

    def close(self):
        try:
            if self.proc.poll() is None and not self.timed_out:
                report=self.req("stop")
                assert report["clean"],report
        finally:
            self.proc.stdin.close()
            try: self.proc.wait(timeout=8*SCALE)
            except sp.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
            self.thread.join(timeout=2)
            self.proc.stdout.close()
            self.stop_peer()
        if not self.timed_out: assert self.proc.returncode==0,self.proc.returncode

    def sync(self):
        self.req("rows",rows=self.payload())

    def payload(self):
        scopes={"root":[],"t1":[],"t1/s1":[],"t2":[]}
        for scope,row in self.static+list(self.rows.values()):
            scopes[scope].append(row)
        for path in ("t1/s1","t1","t2"):
            key=path.split("/")[-1]
            scopes[path.rpartition("/")[0] or "root"].append(
                dict(id=GROUPS[key],group=True,instanced=True,config=scopes[path]))
        return scopes["root"]

    def pid(self,at):
        if at=="node":
            assert self.side.poll() is None
            return self.side.pid
        pid=self.req("status")["runtimes"][at.lower()]
        assert isinstance(pid,int) and pid>0 and pid not in (os.getpid(),self.proc.pid),pid
        return pid

    def kill(self,pid):
        if self.side and self.side.pid==pid:
            self.side.kill()
            self.side.wait(timeout=4)
            return
        os.kill(pid,signal.SIGTERM if os.name=="nt" else signal.SIGKILL)

    def wait_down(self,at):
        for _ in range(150):
            self.req("read",ms=8)
            if at=="node":
                if not self.req("inspect")["resources"]["links"]: return
            elif self.req("status")["runtimes"][at.lower()] is None: return
        raise AssertionError("runtime did not disconnect")

    def place(self,participant):
        config=dict(participant)
        at=config.pop("at")
        label=config["label"]
        scope=config.pop("scope","root")
        emitting=config.get("emitter")
        if at=="host": plugin="fixture:conformance-events"
        elif at=="node":
            plugin="side:py:conformance_events"
            before=self.req("inspect")["resources"]["listeners"]
        else: plugin=at.lower()+":"+entry(self.lang[at],label if emitting else None)
        if not emitting:
            config.setdefault("name",self.case["name"])
            config.setdefault("kind","sync" if self.bail else "async")
            config.setdefault("log","label")
        self.rows[label]=(scope,dict(id=label,name=plugin,config=config))
        if config.get("fails"):
            # A rejected hot edit cannot publish 'failed'. Prove that first.
            reply=self.req("rows",raw=True,rows=self.payload())
            assert "error" in reply and config["fails"]["message"] in reply["error"]["message"],reply
            current=self.req("status")["rows"]
            assert label not in current,current.get(label)
            recorded=self.req("read",ms=4)["log"]
            assert not any(":"+label+"," in item for item in recorded),recorded
            # Activate a committed, waiting row. Its actual failure must be
            # visible, including when the plugin declares another gate.
            self.rows[label][1]["inject"]=list(config.get("inject",[]))+["case-gate"]
            self.sync()
            waiting=self.req("status")["rows"][label]
            assert waiting["state"]=="waiting for its services" and waiting["missing"]==["case-gate"],waiting
            self.req("gate",open=True)
            status=self.req("status")["rows"][label]
            assert status["state"]=="failed" and config["fails"]["message"] in status["error"],status
            return
        self.sync()
        if at=="node":
            for _ in range(140):
                self.req("read",ms=5)
                status=self.req("status")["rows"][label]
                if status["state"]=="failed": raise AssertionError(status)
                if status["state"]=="running" and self.req("inspect")["resources"]["listeners"]>before: break
            else: raise AssertionError(("remote listener missing",before,self.req("inspect")["resources"],status))
        if at=="host":
            for _ in range(200):
                if self.req("status")["rows"][label]["state"]=="running": break
                self.req("read",ms=1)
            else: raise AssertionError("native listener never became ready")

    def prepare(self,spec):
        at=spec["from"]
        ident=spec.get("row","e")
        scope=spec.get("scope","root")
        if at!="host" and (ident not in self.rows or self.rows[ident][0]!=scope):
            self.place(dict(at=at,scope=scope,label=ident,emitter=True))

    def emit(self,spec):
        self.prepare(spec)
        at=spec["from"]
        spec={"name":self.case["name"],**spec}
        scope=spec.get("scope","root")
        sync="dispatchSync" if self.lang.get(at) in COMPILED else "dispatch_sync"
        return self.req("call",raw=True,spec=spec,instance=scope.split("/")[-1] if scope!="root" else "",sync=sync)

    def check_log(self,expect):
        for delay in (4,12,28,60,180,480,1400):
            snapshot=self.req("read",ms=delay)
            actual=snapshot["log"]
            if ("log" not in expect or actual==expect["log"]) and (
                "logContains" not in expect or ordered(actual,expect["logContains"])) and (
                "logUnordered" not in expect or sorted(actual)==sorted(expect["logUnordered"])):
                break
        else: raise AssertionError((expect,actual))
        if "filterSees" not in expect: return
        seen=snapshot["filters"]
        assert [d["row"] for d in seen]==expect["filterSees"], seen
        for desc in seen:
            label=desc["row"]
            scope,row=self.rows[label]
            runtime=row["name"].split(":")[0]
            scope=[] if scope=="root" else [{"group":GROUPS[k],"id":k} for k in scope.split("/")]
            want=dict(row=label,plugin="conformance-events",node=None,scope=scope,
                      runtime=None if runtime=="fixture" else runtime, name=row["config"]["name"],
                      prefix=False, **{"global":False})
            for key,value in want.items():
                assert desc.get(key)==value,(key,want,desc)

    def check(self,result,expect):
        if expect.get("cancelled"):
            error=result.get("error",{})
            assert error.get("name") in ("CancelledError","CancellationError","CancellationException") or (
                self.lang["X"]=="go" and error.get("message")=="context canceled"),result
        elif "throws" in expect:
            assert "error" in result,(expect,result)
            error=result["error"]
            want=expect["throws"]
            for k in ("name","message"):
                if k in want: assert error[k]==want[k],(want,error)
            if "errors" in want:
                graph=error["graph"]
                nodes=graph["nodes"]
                values=nodes[graph["root"]["value"]]["errors"]
                actual=[nodes[child["value"]]["name"] for child in values]
                assert actual==[v["name"] for v in want["errors"]],(want,actual)
        else:
            assert "ok" in result,result
            if "returns" in expect:
                assert normalize(result["ok"])==normalize(expect["returns"]),(expect,result)
        self.check_log(expect)
        if expect.get("reported"):
            for _ in range(100):
                lines=self.errors.read_bytes()[self.offset:].decode("utf-8",errors="replace").splitlines()
                if all(any("failed:" in line and item["name"] in line and
                           (("from row "+item["label"]+" failed:") in line if item.get("filter") else
                            ((item["label"]+": listener of ") in line or ("in row "+item["label"]+" failed:") in line))
                           for line in lines) for item in expect["reported"]): break
                self.req("read",ms=10)
            else: raise AssertionError((expect["reported"],lines[-10:]))

    def run(self,case):
        self.rows={}
        self.sync()
        for _ in range(120):
            self.req("read",ms=2)
            now=self.req("inspect")["resources"]["listeners"]
            if now==self.baseline: break
        else: raise AssertionError(("listeners not released",self.baseline,now))
        self.req("clear")
        self.offset=self.errors.stat().st_size
        self.case=case
        specs=[entry["emit"] for step in case["steps"] for entry in step.get("concurrent",[step]) if "emit" in entry]
        self.bail=bool(specs) and all(item["mode"]=="bail" for item in specs)
        for listener in case["listeners"]: self.place(listener)
        if case["case"]=="disconnect/restart-hears-again": self.prepare(specs[0])
        background=None
        for step in case["steps"]:
            result={"ok":None}
            if step.get("background"):
                background=step["emit"]
                self.prepare(background)
                continue
            if background:
                trigger={"when":step["when"]}
                if "unload" in step:
                    del self.rows[step["unload"]]
                    trigger["rows"]=self.payload()
                else:
                    self.pending=(step["when"],self.pid(step["kill"]))
                self.req("arm",trigger=trigger)
                result=self.emit(background)
                assert self.pending is None,(result,self.pending)
                if "kill" in step: self.wait_down(step["kill"])
                background=None
            elif "kill" in step:
                if "when" in step: self.check_log({"logContains":[step["when"]]})
                self.kill(self.pid(step["kill"]))
                self.wait_down(step["kill"])
            elif "restart" in step:
                self.sync()
                self.pid(step["restart"])
            elif "concurrent" in step:
                assert step.get("hold") and len(specs)==2
                for spec in specs: self.prepare(spec)
                result=self.req("concurrent",raw=True,specs=[{"name":case["name"],**s} for s in specs])
            elif "emit" in step: result=self.emit(step["emit"])
            elif "load" in step: self.place(step["load"])
            elif "unload" in step:
                del self.rows[step["unload"]]
                self.sync()
            elif "update" in step:
                self.rows[step["update"]][1]["config"]["revision"]=1
                self.sync()
            else: raise AssertionError(step)
            self.check(result,step.get("expect",{}))
        assert background is None,case
        if any(step.get("load",{}).get("fails") for step in case["steps"]):
            self.req("gate",open=False)


def applicable(case,x,y,peer):
    return matching(case,x,y) and (peer or all(t["at"]!="node" for t in case["listeners"]))


def main():
    parser=argparse.ArgumentParser()
    parser.add_argument("host",type=Path)
    parser.add_argument("x")
    parser.add_argument("y")
    parser.add_argument("--cases",nargs="+",type=int)
    parser.add_argument("--work",type=Path)
    parser.add_argument("--peer",type=Path,help="second C++ host for the remote cases")
    parser.add_argument("--evidence",type=Path)
    if not __debug__: raise SystemExit("run with assertions enabled")
    args=parser.parse_args()
    failures=[]
    names=[case["case"] for case in CASES]
    assert len(names)==len(set(names))==92,"review new event cases and update the coverage ledger"
    selected=set(args.cases) if args.cases else {
        i for i,case in enumerate(CASES) if applicable(case,args.x,args.y,args.peer is not None)}
    assert selected and selected<=set(range(len(CASES))),selected
    with tempfile.TemporaryDirectory(prefix="rutis event matrix ") as temp:
        work=args.work.resolve() if args.work else Path(temp)
        work.mkdir(exist_ok=True,parents=True)
        matrix=World(args.host.resolve(),work,args.x,args.y,args.peer.resolve() if args.peer else None)
        passed=[]
        try:
            for i,case in sorted(enumerate(CASES),key=lambda pair: pair[1]['case']=='disconnect/node-link'):
                if i not in selected: continue
                try:
                    matrix.run(case)
                    passed.append(i)
                    print("PASS",i,case["case"],flush=True)
                except Exception as error:
                    print("FAIL",i,case["case"],repr(error)[:720],flush=True)
                    failures.append(i)
                    if isinstance(error,(TimeoutError,RuntimeError,BrokenPipeError)): break
        finally:
            matrix.close()
        print(args.x,args.y,len(passed),"passed",len(failures),"failed",failures)
        assert not failures and set(passed)==selected,failures
        if args.evidence:
            args.evidence.write_text(json.dumps({
                "spec":str(SPEC.relative_to(ROOT).as_posix()),"sha256":hashlib.sha256(SPEC.read_bytes()).hexdigest(),
                "x":args.x,"y":args.y,"peer":bool(args.peer),
                "placement":"as written","passed":[names[i] for i in sorted(passed)],
                "not_run":[name for i,name in enumerate(names) if i not in selected],
            },indent=2)+"\n",encoding="utf-8")


if __name__=="__main__": main()
