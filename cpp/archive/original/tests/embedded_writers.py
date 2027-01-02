"""Overlapping calls on different VM lanes, including a retired data owner."""
import argparse
from pathlib import Path
import sys
import tempfile
import time
from embedded_multi import Host, cfg, write, project, metrics

HOME_PY="""
root={'n':0,'limit':9007199254740991,'text':'x','ackPy':0,'ackJs':0,'rev':REV}
import rutis
root['ints']=list(range(256))
def warm(): return rutis.call('reader','watch',root['ints'],root)
def data(): return root
def read(): return [root['rev'],root['n']]
"""
HOME_JS="""
const root={n:0,limit:Number.MAX_SAFE_INTEGER,text:'x',ackPy:0,ackJs:0,rev:REV}
Object.defineProperty(root,'frozen',{value:7,enumerable:true})
root.ints=Array.from({length:256},(_,i)=>i)
exports.warm=()=>rutis.call('reader','watch',root.ints,root)
exports.data=()=>root
exports.read=()=>[root.rev,root.n]
"""
WRITER_PY="""
import rutis,humanize,time
local={'n':0}
def mine(): return local
def connect(x):
    global peer
    peer=x
    return True
def bind(x):
    global obj
    obj=x
    return obj['rev']
def read(): return [obj['rev'],obj['n']]
def modify():
    deadline=time.monotonic()+3
    while not obj.get('signal'):
        if time.monotonic()>deadline: raise TimeoutError('reader late')
    obj['ints'][4]=777
    obj['signal']=2
    return True
def fields(): return [obj['py'],obj['js']]
def run(count,start,cross):
    x=peer if cross else obj
    wait=start/1000-time.time()
    if wait>0: time.sleep(wait)
    obj['ackPy']=start
    while obj['ackJs']!=start:
        if time.time()>start/1000+3: raise TimeoutError('peer late')
    begin=time.time_ns()//1000000
    out=[]
    rejected=0
    for i in range(count):
        out.append(rutis.atomic_add(x,'n'))
        if not i%64: x['py']=humanize.intcomma(7000+i)
        if i%256==0:
            try: rutis.atomic_add(obj,'limit')
            except RuntimeError as e:
                if 'expected safe integers' not in str(e): raise
                rejected+=1
            else: raise AssertionError('overflow accepted')
    return [begin,time.time_ns()//1000000,out,rejected]
def proof(): return [local['n'],local['js']]
def bad(kind):
    if kind=='error':
        obj['py_write']=123
        raise ValueError('python after write')
    if kind=='frozen': obj['frozen']=8
    return rutis.atomic_add(obj,kind)
def inspect_writes(): return [obj['py_write'],obj['js_write'],obj['limit'],obj['text']]
"""
WRITER_JS="""
const semver=require('semver')
let obj,peer
const local={n:0}
exports.mine=()=>local
exports.connect=x=>{peer=x;return true}
exports.bind=x=>{obj=x;return obj.rev}
exports.read=()=>[obj.rev,obj.n]
exports.run=(count,start,cross)=>{
    const x=cross?peer:obj
    const wait=start-Date.now()
    if(wait>0) Atomics.wait(new Int32Array(new SharedArrayBuffer(4)),0,0,wait)
    obj.ackJs=start
    while(obj.ackPy!==start) if(Date.now()>start+3000) throw Error('peer late')
    const begin=Date.now(),out=[]
    let rejected=0
    for(let i=0;i<count;i++){
        out.push(rutis.atomicAdd(x,'n'))
        if(!(i%64)) x.js=semver.major('7.1.2')+i
        if(!(i%256)){
            try {rutis.atomicAdd(obj,'limit');throw Error('overflow accepted')}
            catch(e){if(!String(e).includes('expected safe integers')) throw e;rejected++}
        }
    }
    return [begin,Date.now(),out,rejected]
}
exports.proof=()=>[local.n,local.py]
exports.bad=kind=>{
    if(kind==='error'){obj.js_write=456;throw Error('js after write')}
    return rutis.atomicAdd(obj,kind)
}
exports.inspect_writes=()=>[obj.py_write,obj.js_write,obj.limit,obj.text]
"""
WATCH_PY="""
import time
def watch(x,root):
    it=iter(x)
    for j in range(4): assert next(it)==j
    root['signal']=1
    end=time.monotonic()+3
    while root['signal']!=2:
        if time.monotonic()>end: raise TimeoutError('writer late')
    return next(it)
"""
WATCH_JS="""
exports.watch=(x,root)=>{
    const it=x[Symbol.iterator]()
    for(let j=0;j<4;j++) if(it.next().value!==j) throw Error('bad prefix')
    root.signal=1
    const end=Date.now()+3000
    while(root.signal!==2) if(Date.now()>end) throw Error('writer late')
    return it.next().value
}
"""
DRIVER="""
import rutis
def bind():
    x=rutis.call('home','data')
    first=rutis.call('wp','bind',x)
    assert rutis.call('wj','bind',x)==first
    return first
def connect():
    a=rutis.call('wp','mine')
    b=rutis.call('wj','mine')
    assert rutis.call('wp','connect',b)
    return rutis.call('wj','connect',a)
"""

def run(host,packages,kind,count,rounds,psutil):
    with tempfile.TemporaryDirectory(prefix='rutis writers ') as tmp:
        d=Path(tmp)
        code=HOME_PY if kind=='py' else HOME_JS
        filename=d/'a'/('home.py' if kind=='py' else 'home.cjs')
        writers=['wp','wj']
        project(d,packages,{'home':(kind,code.replace('REV','0')),
                'reader':('py',WATCH_PY) if kind=='js' else ('js',WATCH_JS),
                'wp':('py',WRITER_PY),'wj':('js',WRITER_JS),'driver':('py',DRIVER)},
                {'driver':[*writers,'home'],'home':['reader']})
        with Host(host,d) as h:
            proc=psutil.Process(h.proc.pid)
            before=metrics(proc)
            def bind(rev):
                assert h.call('driver.bind')==rev
            bind(0)
            ticket=h.op('start',target='home.warm',args=[])
            assert h.call('wp.modify')
            deadline=time.monotonic()+5
            while True:
                answer=h.op('result',ticket=ticket)
                if answer['done']: break
                assert time.monotonic()<deadline
            assert answer['value']==777,answer
            assert h.call('driver.connect')
            samples=[]
            def pair(cross,offset,reload_to=None):
                start=int(time.time()*1000)+100
                tickets=[h.op('start',target=w+'.run',args=[count,start,cross]) for w in writers]
                busy=False
                reload_start=reload_end=None
                if reload_to is not None:
                    write(filename,code.replace('REV',str(reload_to)))
                    time.sleep(max(0,(start+1)/1000-time.time()))
                    reload_start=time.time_ns()//1000000
                    try: h.op('reload',refresh=['home'])
                    except RuntimeError as e:
                        if 'state busy, retry reload' not in str(e): raise
                        busy=True
                    reload_end=time.time_ns()//1000000
                def get(ticket):
                    end=time.monotonic()+10
                    while time.monotonic()<end:
                        answer=h.op('result',ticket=ticket)
                        if answer['done']: return answer['value']
                    raise TimeoutError('pending writer')
                (a,b,x,u),(c,e,y,v)=map(get,tickets)
                assert u==v==(count+255)//256
                if cross:
                    assert x==y==list(range(1,count+1))
                    i=(count-1)//64*64
                    assert h.call('wp.proof')==[count,7+i]
                    assert h.call('wj.proof')==[count,f'{7000+i:,}']
                else:
                    assert sorted(x+y)==list(range(offset+1,offset+1+2*count))
                    i=(count-1)//64*64
                    assert h.call('wp.fields')==[f'{7000+i:,}',7+i]
                if busy:
                    assert h.call('home.read')==[0,offset+2*count]
                    h.op('reload',refresh=['home'])
                samples.append(dict(cross=cross,rejected=u+v,reload=reload_to,busy=busy,
                                    reload_overlap_ms=max(0,min(reload_end,b,e)-max(reload_start,a,c)) if reload_to else None,
                                    wall_ms=max(b,e)-min(a,c),
                                    overlap_ms=min(b,e)-max(a,c),**metrics(proc)))
            pair(True,0)
            failures=0
            for w in writers:
                for key in ['limit','text','absent','error']:
                    msg=h.call(w+'.bad',key,error=True)
                    assert ('safe integers' if key in ('text','limit') else
                            'missing graph key' if key=='absent' else 'after write') in msg,msg
                    failures+=1
            if kind=='js':
                assert h.call('wp.bad','frozen',error=True)
                failures+=1
            for w in writers: assert h.call(w+'.inspect_writes')==[123,456,2**53-1,'x']
            for i in range(rounds): pair(False,i*count*2)
            write(filename,'invalid syntax {')
            assert h.op('reload',refresh=['home'],error=True)
            assert h.call('home.read')==[0,2*rounds*count]
            pair(False,2*rounds*count,1)
            for w in writers: assert h.call(w+'.read')==[0,(rounds+1)*2*count]
            assert h.call('home.read')==[1,0]
            bind(1)
            pair(False,0)
            assert h.call('home.read')==[1,2*count]
            until=time.monotonic()+4
            while proc.num_threads()>before['threads'] and time.monotonic()<until: time.sleep(.04)
            after=metrics(proc)
            assert after['threads']<=before['threads']
            assert all(s['overlap_ms']>0 for s in samples),samples
            print(kind,failures,count,[(s['wall_ms'],s['overlap_ms']) for s in samples],before,after,flush=True)
            return dict(owner=kind,count=count,failures=failures,before=before,after=after,samples=samples)

if __name__=='__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('host',type=Path)
    parser.add_argument('packages',type=Path)
    parser.add_argument('--count',type=int,default=512)
    parser.add_argument('--rounds',type=int,default=2)
    parser.add_argument('--output',type=Path)
    a=parser.parse_args()
    host,packages=a.host.resolve(),a.packages.resolve()
    sys.path.insert(0,str(packages/'tools'))
    import psutil
    results=[]
    for kind in ('py','js'):
        results.append(run(host,packages,kind,a.count,a.rounds,psutil))
        if a.output: cfg(a.output,results)
