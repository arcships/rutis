"""Use one contract with two independent type checkers and a live inspect snapshot."""
import json
from pathlib import Path
import shutil
import subprocess as sp
import sys
import tempfile

from host import ENV, ROOT, HOST, request
from reload import live, write

PY='''
from contract import Context, MissingNote, Note
async def accept(note: Note) -> bool:
    return note["amount"] > 0
async def consume(ctx: Context, error: MissingNote) -> int:
    notes=ctx.use("notes")
    n=await notes.find(9)
    assert n["labels"][4] in n["tags"]
    assert n["when"].year >= n["day"].year
    assert error.code=="NOTE_MISSING" and error.data==4
    c=ctx.get("cache")
    if c is not None:
        assert c.latest()[0]["owner"]==n["owner"]
    ctx.on("note.changed",lambda note: note["id"]==9)
    await notes.save(n,accept)
    return notes.count()
'''
BAD_PY='''
from contract import Context
async def invalid(ctx: Context) -> None:
    notes=ctx.use("notes")
    await notes.find("9")
    await notes.count()
    ctx.get("cache").latest()
    await notes.save(await notes.find(9),lambda n: True)
    ctx.on("note.changed",lambda note: "yes")
    ctx.use("cache")
'''
TS='''
import type { Context, MissingNote, NoteInput } from './contract'
import {date, datetime, time, decimal, uuid} from '@arcships/rutis/advanced'
async function consume(ctx:Context, error:MissingNote) {
  const notes=ctx.use("notes")
  const n=await notes.find(9n)
  const label:string|undefined=n.labels.get(4)
  const valid:boolean=n.tags.has(label||"") && n.when instanceof Date
  const item:NoteInput={...n,previous:null,day:date(n.day),local:datetime(n.local),time:time(n.time),
      amount:decimal(n.amount),owner:uuid(n.owner)}
  if (error.name==="MissingNote") console.log(error.data.toFixed())
  ctx.get("cache")?.latest()[0].picture?.slice()
  ctx.on("note.changed",note=>note.id===9n)
  const ok:boolean=await notes.save(item,async note=>note.title===n.title)
  return notes.count()+Number(valid && ok)
}
'''
BAD_TS='''
import type {Context, NoteInput} from "./contract"
async function invalid(ctx:Context,n:NoteInput) {
  const notes=ctx.use("notes")
  await notes.find("9")
  const x:Promise<number>=notes.count()
  ctx.get("cache").latest()
  await notes.save(n,()=>true)
  ctx.on("note.changed",n=>"yes")
  ctx.use("cache")
}
'''
PROVIDER='''
from rutis import define_plugin
def apply(ctx,cfg):
    class Notes:
        def count(self): return 42
        async def find(self,i): return {"id":i}
        async def save(self,n,accept): return await accept(n)
    ctx.provide("notes",Notes())
plugin=define_plugin(apply,provides={"notes":{"count":"sync","find":"async","save":"async"}})
'''


def command(work,*args,fail=None):
    result=sp.run([HOST,"types",*args],cwd=work,env=ENV,text=True,capture_output=True,timeout=12)
    assert result.returncode==(1 if fail else 0),result
    if fail is not None: assert fail in result.stderr,result
    return result.stdout


def check(work,name,args,expected=0):
    result=sp.run([name,*args],cwd=work,env=ENV,capture_output=True,timeout=75,text=True)
    output=result.stdout+result.stderr
    if not expected:
        assert result.returncode==0,output
        return
    assert result.returncode!=0,output
    if "pyright" in name:
        locations={d["range"]["start"]["line"]+1 for d in json.loads(result.stdout)["generalDiagnostics"]
                   if d["severity"]=="error" and d["file"].endswith("bad.py")}
    else:
        import re
        locations={int(i) for i in re.findall(r"bad\.ts\((\d+),",output)}
    assert set(range(5,5+expected))<=locations,(locations,output)


def checkers(work):
    sdk=work/"node_modules/@arcships/rutis"
    sdk.mkdir(parents=True)
    for filename in ["package.json","src/index.d.ts","src/advanced.d.ts"]:
        (sdk/filename).parent.mkdir(exist_ok=True)
        shutil.copy2(ROOT/"node/rutis"/filename,sdk/filename)
    for name,content in {"good.ts":TS,"good.py":PY,"bad.ts":BAD_TS,"bad.py":BAD_PY}.items():
        write(work/name,content)
    write(work/"package.json",{"type":"module"})
    pyright=shutil.which("pyright")
    tsc=shutil.which("tsc")
    assert pyright and tsc,"install pyright and typescript, then add their .bin directory to PATH"
    flags=["--noEmit","--strict","--target","ES2022","--module","ESNext","--moduleResolution","bundler"]
    check(work,tsc,[*flags,"good.ts"])
    check(work,tsc,[*flags,"bad.ts"],6)
    check(work,pyright,["--pythonversion","3.12","contract.py","good.py"])
    check(work,pyright,["--pythonversion","3.12","--outputjson","bad.py"],6)
    print("PASS tsc and pyright accept valid clients and independently reject 6 signature mistakes each")


def test(work):
    file=work/"rutis.contract.json"
    shutil.copy2(ROOT/"cpp/examples/contracts/rutis.contract.json",file)
    doc=json.loads(file.read_bytes())
    (work/"notes.py").write_text(PROVIDER)
    write(work/"rutis.json",{"runtimes":{"py":{"python":sys.executable}},"rows":[{"id":"notes-row","name":"py:notes"}]})
    with live(work,"run") as (p,_):
        assert request(p,"call",target="notes.count")==42
        snapshot=request(p,"inspect")
    write(work/"inspect.json",snapshot)
    flags=[".","--against","inspect.json","-o","contract.d.ts","--python","contract.py"]
    command(work,*flags)
    output=(work/"contract.d.ts").read_text()
    assert "TaggedValue" in output and "Promise<Note>" in output
    assert command(work,file)==output
    sp.run([sys.executable,"-B","contract.py"],cwd=work,check=True)
    methods=doc["services"]["notes"]["methods"]
    methods["count"]["kind"]="async"
    write(file,doc)
    command(work,*flags,fail='notes.count: expected async, inspect reports "sync"')
    methods["count"]["kind"]="sync"
    methods["find"]["returns"]="NotDeclared"
    write(file,doc)
    command(work,*flags,fail="unknown type")
    methods["find"]["returns"]="Note"
    doc["records"]["Note"]["class"]="string"
    write(file,doc)
    command(work,*flags,fail="invalid identifier")
    del doc["records"]["Note"]["class"]
    write(file,doc)
    command(work,"-o",file,fail="inputs and outputs must be different files")
    assert json.loads(file.read_bytes())==doc and (work/"contract.d.ts").read_text()==output
    print("PASS real method table, optional service, named error and protected outputs on invalid input")
    if "--checkers" in sys.argv: checkers(work)


if __name__=="__main__":
    if not __debug__: raise SystemExit("run with assertions enabled")
    with tempfile.TemporaryDirectory(prefix="rutis types ") as here: test(Path(here))
