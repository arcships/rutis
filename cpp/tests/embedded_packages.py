"""End-to-end package tests. Run embedded_prepare.py once to populate --packages."""
import argparse
from contextlib import suppress
import json
import os
from pathlib import Path
import queue
import shutil
import subprocess
import sys
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[2]
PY_FLOW = '''
import os, sys, humanize
REVISION = 0
def info():
    return [os.getpid(), sys.version.split()[0], humanize.__version__, REVISION]
def compute(count):
    n = 0
    for _ in range(count):
        n += rutis.call("versions","major","3.2.1")
    return humanize.intcomma(n * 1000 + REVISION)
def explode():
    raise ValueError("expected Python failure")
def forbidden():
    return rutis.call("words","intcomma",4)
def invalid():
    return set([1,2])
def image():
    from PIL import Image
    return list(Image.new("RGB",(1,1),(5,6,7)).getpixel((0,0)))
async def later():
    import asyncio
    await asyncio.sleep(.002)
    return 7
'''
JS_FLOW = '''
const semver=require("semver")
const REVISION=0
exports.info=()=>[process.pid,process.version,require("semver/package.json").version,REVISION]
exports.compute=count=>{
    let result;
    for(let i=0;i<count;i++) result=rutis.call("words","intcomma",semver.major("3.2.1")*1000+REVISION)
    return result
}
exports.later=async()=>{await new Promise(r=>setTimeout(r,3));return 8}
exports.ws=()=>{const ws=require("ws");const s=new ws.WebSocketServer({noServer:true});s.close();return ws.OPEN}
exports.crc=()=>require("@node-rs/crc32").crc32(Buffer.from("123456789"))
exports.explode=()=>{throw Error("expected Node failure")}
exports.invalid=()=>new Map()
'''

def write(path, text):
    path.write_text(text, encoding='utf8')

def cfg(path, data):
    write(path,json.dumps(data,ensure_ascii=False,indent=2))

class Host:
    def __init__(self, exe, project, mode='run'):
        env=dict(os.environ, PYTHONDONTWRITEBYTECODE='1',RUTIS_PYTHON_PATH=str(ROOT/'python/rutis'),
                 RUTIS_PYTHON_HOME=sys.base_prefix, PATH=sys.base_prefix+os.pathsep+os.environ['PATH'])
        self.t0=time.perf_counter()
        self.proc=subprocess.Popen([str(exe),mode,'--stdio','--wait-ready'],cwd=project,
            env=env,stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,
            encoding='utf8',errors='replace')
        self.lines=queue.Queue()
        self.diag=[]
        def drain():
            for line in self.proc.stdout:
                if line.startswith('rutis> '):
                    self.lines.put(line[7:])
                else:
                    self.diag.append(line.strip())
            self.lines.put(None)
        self.reader=threading.Thread(target=drain,daemon=True)
        self.reader.start()
        try:
            self.first=self.receive()
            self.start_ms=(time.perf_counter()-self.t0)*1000
        except BaseException:
            self.stop()
            raise

    def receive(self, error=False):
        try:
            line=self.lines.get(timeout=20)
        except queue.Empty:
            raise TimeoutError(self.diag[-8:])
        if line is None:
            raise RuntimeError((self.proc.poll(),self.diag[-8:]))
        reply=json.loads(line)
        if error:
            assert not reply['ok'],reply
            return reply['error']
        if not reply['ok']:
            raise RuntimeError((reply,self.diag[-6:]))
        return reply['value']

    def op(self,op,error=False,**kwargs):
        self.proc.stdin.write(json.dumps(dict(op=op,**kwargs))+'\n')
        self.proc.stdin.flush()
        return self.receive(error)
    def call(self,method,*args,error=False):
        return self.op('call',target=method,args=list(args),error=error)
    def stop(self):
        try:
            if self.proc.poll() is None:
                with suppress(OSError):
                    self.proc.stdin.write('{"op":"shutdown"}\n')
                    self.proc.stdin.flush()
                self.proc.wait(10)
        finally:
            if self.proc.poll() is None:
                self.proc.kill()
                self.proc.wait()
            self.reader.join(2)
            self.proc.stdout.close()
            with suppress(OSError):
                self.proc.stdin.close()
    def __enter__(self):
        return self
    def __exit__(self,kind,*_):
        self.stop()
        if not kind:
            assert self.proc.returncode==0,(self.proc.returncode,self.diag[-8:])

def project(work, packages, both=False):
    for name in ('a','b') if both else ('a',):
        # Dependencies stay untouched. Use private copies because tests edit source.
        shutil.copytree(packages/name,work/name)
        write(work/name/'pyflow.py','import rutis\n'+PY_FLOW)
        write(work/name/'jsflow.cjs', JS_FLOW)
    py,js={},{}
    rows=[]
    def add(lang,reg,key,root,mod,inject=(),service=None,active=True):
        reg[key]={'root':root,'module':mod,'service':service or key}
        if mod in ('pyflow','./jsflow.cjs'):
            reg[key]['watch']=['pyflow.py' if lang=='pypkg' else 'jsflow.cjs']
        if active:
            rows.append({'id':key,'name':lang+':'+key,'inject':list(inject)})
    add('pypkg',py,'words','a','humanize')
    add('jspkg',js,'versions','a','semver')
    add('pypkg',py,'pyflow','a','pyflow',['versions'])
    add('jspkg',js,'jsflow','a','./jsflow.cjs',['words'])
    if both:
        add('pypkg',py,'pyother','b','pyflow',['versions'])
        add('jspkg',js,'jsother','b','./jsflow.cjs',['words'])
        add('pypkg',py,'pynew','b','pyflow',['versions'],'pyflow',False)
        add('jspkg',js,'jsnew','b','./jsflow.cjs',['words'],'jsflow',False)
    doc={'format':1,'runtimes':{'pypkg':{'modules':py},'jspkg':{'modules':js}},'rows':rows}
    cfg(work/'rutis.json',doc)
    return doc

def exercise(exe,packages):
    with tempfile.TemporaryDirectory(prefix='rutis pkg ') as folder:
        d=Path(folder)
        doc=project(d,packages,True)
        doc['runtimes']['pypkg']['modules']['words']['batch']=True
        doc['runtimes']['jspkg']['modules']['versions']['batch']=True
        cfg(d/'rutis.json',doc)
        write(d/'a/pyflow.py','import rutis\n'+PY_FLOW+'''
def majors():
    return rutis.call_many("versions","major",[["3.2.1"],["7.0.1"]])
def unbound():
    return rutis.call_many("words","intcomma",[[1000]])
''')
        write(d/'a/jsflow.cjs',JS_FLOW+'''
exports.format=()=>rutis.callMany("words","intcomma",[[1000],[2000]])
''')
        outside=d/'node_modules'/'outside-test-package'
        outside.mkdir(parents=True)
        write(outside/'index.js','module.exports=1')
        with Host(exe,d) as h:
            assert not h.first['runtimes'],h.first
            assert all(row['state']=='running' for row in h.first['rows'].values()),h.first
            print('initial',h.proc.pid,flush=True)
            for svc,version in [('pyflow','4.12.1'),('pyother','4.13.0'),('jsflow','7.7.2'),('jsother','7.7.3')]:
                got=h.call(svc+'.info')
                print(svc,got,flush=True)
                assert got[0]==h.proc.pid and got[2:]==[version,0],got
            # These two services come straight from PyPI and npm, no wrapper files.
            assert h.call('words.intcomma',12345)=='12,345'
            assert h.call('versions.satisfies','2.3.4','^2.0.0') is True
            assert h.call('pyflow.majors')==[3,7]
            assert h.call('jsflow.format')==['1,000','2,000']
            assert 'unbound' in h.call('pyflow.unbound',error=True)
            for lang in ('py','js'):
                assert h.call(lang+'flow.compute',1)=='3,000'
                assert 'expected' in h.call(lang+'flow.explode',error=True)
                assert h.call(lang+'flow.invalid',error=True)
                assert h.call(lang+'flow.compute',1)=='3,000'
            assert 'unbound' in h.call('pyflow.forbidden',error=True)
            assert h.call('jsflow.ws')==1
            assert h.call('jsflow.later')==8
            assert h.call('pyflow.later')==7
            # This pinned Pillow build has no subinterpreter support.
            assert 'subinterpreter' in h.call('pyflow.image',error=True)
            assert h.call('jsflow.crc')==0xcbf43926
            assert h.call('jsother.crc')==0xcbf43926
            assert h.call('pyflow.compute',1)=='3,000'
            print('bidirectional, async, validation OK',flush=True)
            write(d/'a/jsflow.cjs','require("outside-test-package")\n'+JS_FLOW)
            assert 'outside package root' in h.op('reload',error=True,refresh=['jsflow'])
            assert h.call('jsflow.compute',1)=='3,000'
            write(d/'a/jsflow.cjs',JS_FLOW)
            for lang,path,source,old,new in [('py','pyflow.py','import rutis\n'+PY_FLOW,'REVISION = 0','REVISION = 1'),
                                               ('js','jsflow.cjs',JS_FLOW,'REVISION=0','REVISION=1')]:
                svc=lang+'flow'
                write(d/'a'/path,source.replace(old,new))
                h.op('reload',refresh=[svc])
                assert h.call(svc+'.compute',1)=='3,001'
                assert h.call(lang+'other.compute',1)=='3,000'
                write(d/'a'/path,'not valid syntax {')
                print('rejected',svc,h.op('reload',error=True,refresh=[svc])[:120],flush=True)
                assert h.call(svc+'.compute',1)=='3,001'
                write(d/'a'/path,source)
            # Keep service names, switch the independently installed version roots.
            for row in doc['rows']:
                if row['id'] in ('pyflow','jsflow'):
                    lang=row['id'][:2]
                    row['name']=('pypkg:' if lang=='py' else 'jspkg:')+lang+'new'
            cfg(d/'rutis.json',doc)
            status=h.op('reload')
            for name in ('pyother','jsother','words','versions'):
                assert status['rows'][name]['generation']==h.first['rows'][name]['generation']
            for svc,v in [('pyflow','4.13.0'),('jsflow','7.7.3')]:
                got=h.call(svc+'.info')
                assert got[0]==h.proc.pid and got[2:]==[v,0],got
                assert h.call(svc+'.compute',1)=='3,000'
            assert h.call('jsflow.crc')==0xcbf43926
            print('version switch and preserved siblings OK',flush=True)
        with Host(exe,d) as h:
            assert h.call('pyflow.info')[2]=='4.13.0'
            assert h.call('jsflow.info')[2]=='7.7.3'
            print('restart OK',flush=True)
        # Also exercise the automatic watcher with no explicit reload request.
        cfg(d/'rutis.json',project_for_watch(doc))
        with Host(exe,d,'dev') as h:
            for lang,file,token in [('py','pyflow.py','REVISION = 0'),('js','jsflow.cjs','REVISION=0')]:
                path=d/'a'/file
                before=path.read_text(encoding='utf8')
                assert token in before
                start=time.perf_counter()
                write(path,before.replace(token,token[:-1]+'9'))
                while h.call(lang+'flow.compute',1)!='3,009':
                    assert time.perf_counter()-start<8,h.diag
                    time.sleep(.025)
                assert h.call(lang+'other.compute',1)=='3,000'
                print('watch',lang,round((time.perf_counter()-start)*1000),'ms',flush=True)

def exercise_shared(exe):
    # Intentionally stateful probes make accidental cache sharing observable.
    sources = {
        'py': ('.py', '''import rutis, time
counter=0
def get(): return counter
def inc(n):
    global counter
    if n < 0: raise ValueError("negative")
    counter+=n
    return counter
def forbidden(): return rutis.call("other","get")
def slow():
    time.sleep(.1)
    return inc(1)
async def later(n):
    import asyncio
    await asyncio.sleep(.002)
    return n
''', '''import alpha
def get(): return 100+alpha.get()
'''),
        'js': ('.cjs', '''let counter=0
exports.get=()=>counter
exports.inc=n=>{if(n<0)throw Error("negative");return counter+=n}
exports.forbidden=()=>rutis.call("other","get")
exports.slow=async()=>{await new Promise(r=>setTimeout(r,100));return exports.inc(1)}
exports.later=async n=>{await new Promise(r=>setTimeout(r,2));return n}
''', '''const alpha=require("./alpha.cjs")
exports.get=()=>100+alpha.get()
''')
    }
    with tempfile.TemporaryDirectory(prefix='rutis groups ') as folder:
        d=Path(folder)
        for root in ['a','b']:
            (d/root).mkdir()
        doc={'format':1,'runtimes':{},'rows':[]}
        for lang,(ext,alpha,beta) in sources.items():
            for root in ['a','b']:
                write(d/root/('alpha'+ext),alpha)
            write(d/'a'/('beta'+ext),beta)
            modules={}
            runtime=lang+'pkg'
            doc['runtimes'][runtime]={'modules':modules}
            for name,root,entry,group in [('one','a','alpha','utils'),('two','a','beta','utils'),
                                           ('other','a','alpha','other'),('private','a','alpha',''),
                                           ('second','b','alpha','utils')]:
                key=lang+name
                mod=entry if lang=='py' else './'+entry+ext
                modules[key]={'root':root,'module':mod,'batch':name=='one'}
                if group:
                    modules[key]['share']=group
                doc['rows'].append({'id':key,'name':runtime+':'+key})
        cfg(d/'rutis.json',doc)
        with Host(exe,d) as h:
            def wait(ticket):
                deadline=time.monotonic()+4
                while time.monotonic()<deadline:
                    res=h.op('result',ticket=ticket)
                    if res['done']:
                        return res['value']
                    time.sleep(.005)
                raise AssertionError('stalled ticket '+ticket)
            for lang,(ext,alpha,beta) in sources.items():
                a,b=lang+'one',lang+'two'
                batch=a+'.__rutis_many'
                assert h.call(batch,'inc',[[1],[2]])==[1,3]
                assert h.call(b+'.get')==103
                assert h.call(batch,'later',[[7],[3]])==[7,3]
                assert h.call(batch,'inc',[])==[]
                assert 'unknown batch method' in h.call(batch,'__rutis_many',[],error=True)
                assert 'unknown batch method' in h.call(batch,'_private',[],error=True)
                assert '1024' in h.call(batch,'inc',[[1]]*1025,error=True)
                assert 'argument list' in h.call(batch,'inc',[[1],1],error=True)
                assert h.call(a+'.get')==3
                assert 'negative' in h.call(batch,'inc',[[1],[-1],[9]],error=True)
                assert h.call(a+'.get')==4
                assert 'has no method' in h.call(b+'.__rutis_many','get',[[]],error=True)
                assert 'shared package cannot call other services' in h.call(a+'.forbidden',error=True)
                for sibling in ['other','private','second']:
                    assert h.call(lang+sibling+'.get')==0
                first=h.op('start',target=a+'.slow',args=[])
                second=h.op('start',target=b+'.get',args=[])
                assert wait(first)==5 and wait(second)==105
                file=d/'a'/('beta'+ext)
                write(file,'not valid syntax {')
                assert h.op('reload',refresh=[a,b],error=True)
                assert h.call(a+'.get')==5 and h.call(b+'.get')==105
                write(file,beta)
                h.op('reload',refresh=[a])
                assert h.call(a+'.get')==0 and h.call(b+'.get')==105
                h.op('reload',refresh=[a,b])
                assert h.call(a+'.inc',2)==2 and h.call(b+'.get')==102
                print('sharing, batch, queue, rollback and regroup OK',lang,flush=True)

def exercise_buffers(exe,packages):
    sys.path.insert(0,str(packages/'tools'))
    import psutil
    with tempfile.TemporaryDirectory(prefix='rutis bytes ') as folder:
        d=Path(folder)
        shutil.copytree(packages/'a',d/'a')
        write(d/'a/checks.py','''import rutis, crc32c
def digest(x):
    assert isinstance(x,memoryview)
    return crc32c.crc32c(x)
def verify():
    x=bytearray(9)
    x[:]=b"123456789"
    return rutis.call("js","digest",x)
def probe(fresh):
    block=bytearray(524288)
    for i in range(64):
        if fresh: block=bytearray(524288)
        block[-1]=i
        assert rutis.call("js","read",block)==i
    return True
''')
        write(d/'a/checks.cjs','''const {crc32}=require("@node-rs/crc32")
exports.digest=x=>crc32(x)
exports.read=x=>x[x.length-1]
exports.verify=()=>{
    const x=Buffer.alloc(9)
    x.write("123456789")
    return rutis.call("py","digest",x)
}
''')
        doc={'format':1,'rows':[],'runtimes':{}}
        for lang,other,entry in [('py','js','checks'),('js','py','./checks.cjs')]:
            mod={'root':'a','module':entry}
            doc['runtimes'][lang+'pkg']={'modules':{lang:mod,'src'+lang:mod}}
            doc['rows'].extend([{'id':lang,'name':lang+'pkg:'+lang},
                                {'id':'src'+lang,'name':lang+'pkg:src'+lang,'inject':[other]}])
        cfg(d/'rutis.json',doc)
        with Host(exe,d) as h:
            assert h.call('srcpy.verify')==0xcbf43926
            assert h.call('srcjs.verify')==0xe3069283
            p=psutil.Process(h.proc.pid)
            for fresh in (False,True):
                samples=[p.memory_info().private]
                for _ in range(8):
                    assert h.call('srcpy.probe',fresh)
                    samples.append(p.memory_info().private)
                # Without a libuv turn the 512 distinct stores pin 256 MiB.
                # Allow several GC cycles and allocator slack on Windows.
                assert max(samples)-samples[0]<192*2**20,samples
                print('private MiB','fresh' if fresh else 'reuse',
                      [round(n/2**20,1) for n in samples],flush=True)

def project_for_watch(doc):
    for row in doc['rows']:
        if row['id'] in ('pyflow','jsflow'):
            row['name']=('pypkg:' if row['id']=='pyflow' else 'jspkg:')+row['id']
    return doc

if __name__=='__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('host',type=Path)
    parser.add_argument('packages',type=Path)
    a=parser.parse_args()
    exercise(a.host.resolve(),a.packages.resolve())
    exercise_shared(a.host.resolve())
    exercise_buffers(a.host.resolve(),a.packages.resolve())
