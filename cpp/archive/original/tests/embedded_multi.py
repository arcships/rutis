"""Native rings across isolated interpreters. Each test keeps genuine package roots."""
import argparse
from pathlib import Path
import shutil
import sys
import tempfile
import time
from embedded_graphs import Host, cfg, write, sample
from embedded_cycles import PY_BASE, JS_BASE

RING_PY=PY_BASE+"""
def create(i,hold):
    x=make(i)
    x['version']=humanize.intcomma(7000)
    x['self']=x
    if hold: keep[0]=x
    return x
def check(n):
    x=keep[0]
    for j in range(n):
        assert x['self'] is x
        assert x['version'] in ('7,000',7)
        x=x['next']
    assert x is keep[0]
    return x['data']['i']
"""
RING_JS=JS_BASE+"""
let anchor
const capture=x=>()=>x
exports.clear=()=>{keep.clear();anchor=null;delete globalThis.__ringAnchor;return true}
exports.create=(i,hold)=>{
    const x=make(i)
    x.version=major('7.1.0')
    x.self=x
    if(hold) {
        if(i%3===0) anchor=capture(x)
        if(i%3===1) keep.set(0,x)
        if(i%3===2) globalThis.__ringAnchor=x
    }
    return x
}
exports.check=n=>{
    const original=anchor?.()||keep.get(0)||globalThis.__ringAnchor
    let x=original
    for(let j=0;j<n;j++){
        if(x.self!==x || ![7,'7,000'].includes(x.version)) throw Error('broken alias')
        x=x.next
    }
    if(x!==original) throw Error('broken ring')
    return x.data.i
}
"""
DRIVER="""
import rutis
def build(names,n):
    for i in range(n):
        row=[rutis.call(name,'create',i,i==k) for k,name in enumerate(names)]
        for j,x in enumerate(row):
            y=row[(j+1)%len(row)]
            x['next']=y
            assert x['next'] is y
    return n
"""
def project(path,packages,scripts,deps):
    shutil.copytree(packages/'a',path/'a')
    doc={'format':1,'runtimes':{},'rows':[]}
    for name,(kind,code) in scripts.items():
        file=name+('.py' if kind=='py' else '.cjs')
        write(path/'a'/file,code)
        key=kind+'pkg'
        modules=doc['runtimes'].setdefault(key,{'modules':{}})['modules']
        modules[name]={'root':'a','module':name if kind=='py' else './'+file}
        doc['rows'].append({'id':name,'name':key+':'+name,'inject':deps.get(name,[])})
    cfg(path/'rutis.json',doc)

def metrics(proc):
    t=proc.cpu_times()
    return dict(cpu_ms=(t.user+t.system)*1000,
                peak_mib=round(proc.memory_info().peak_wset/2**20,3),**sample(proc))

# A live WeakMap key must keep only its value's ring alive. Moving the
# reference onto a function property must preserve identity.
OPAQUE_JS="""
let hidden
exports.hide=()=>{
    hidden=new WeakMap([[exports.check,anchor()]])
    anchor=null
    return true
}
exports.reveal=()=>{
    exports.check.saved=hidden.get(exports.check)
    hidden=null
    return true
}
exports.restore=()=>{
    anchor=capture(exports.check.saved)
    delete exports.check.saved
    return true
}
"""
def ring(host,packages,shape,n,psutil,probe=False):
    with tempfile.TemporaryDirectory(prefix='rutis rings ') as tmp:
        d=Path(tmp)
        scripts={'r'+str(i):(('py',RING_PY) if ch=='p' else ('js',RING_JS))
                 for i,ch in enumerate(shape)}
        if probe: scripts["r0"]=("js",RING_JS+OPAQUE_JS)
        names=list(scripts)
        scripts['driver']=('py',DRIVER)
        project(d,packages,scripts,{'driver':names})
        with Host(host,d) as h:
            p=psutil.Process(h.proc.pid)
            before=metrics(p)
            start=time.perf_counter()
            assert h.call('driver.build',names,n)==n
            build=round((time.perf_counter()-start)*1000,3)
            probes=[]
            observed=names.copy()
            def wait(expected):
                start=time.perf_counter()
                while True:
                    time.sleep(.1)
                    actual=[h.call(name+'.alive') for name in observed]
                    ms=round((time.perf_counter()-start)*1000,3)
                    probes.append(dict(actual=actual,expected=expected,ms=ms,**metrics(p)))
                    if actual==[expected]*len(observed): return ms
                    assert min(actual)>=expected and ms<7000,(shape,probes[-3:],h.diag[-8:])
            first=wait(len(names))
            if probe:
                assert h.call('r0.hide')
                for name in names[1:]: assert h.call(name+'.clear')
                wait(1)
                assert h.call('r0.reveal')
                wait(1)
                assert h.call('r0.restore')
                observed=['r0']
            reload_ms=None
            if shape in ('pjpj','jpj'):
                # Rotate a member while rings retained by other VMs are live.
                kind,code=scripts[names[0]]
                file=d/'a'/('r0.py' if kind=='py' else 'r0.cjs')
                write(file,'invalid syntax {')
                assert h.op('reload',refresh=['r0'],error=True)
                assert h.call('r0.check',len(names))==0
                write(file,code)
                assert h.call('r0.clear')
                start=time.perf_counter()
                h.op('reload',refresh=['r0'])
                assert h.call('r0.alive')==0
                assert h.call('r1.check',len(names))==1
                reload_ms=round(1000*(time.perf_counter()-start),3)
                observed.pop(0)
                wait(len(observed))
            for name in observed:
                assert h.call(name+'.check',len(names))==names.index(name)
                assert h.call(name+'.clear')
            last=wait(0)
            until=time.monotonic()+7
            while p.num_threads()>before['threads'] and time.monotonic()<until: time.sleep(.05)
            after=metrics(p)
            assert after['threads']<=before['threads'],(before,after)
            print(shape,n,build,first,last,before,after,flush=True)
            return dict(shape=shape,count=n,reload_ms=reload_ms,before=before,build_ms=build,first_ms=first,
                        last_ms=last,probes=probes,after=after)
if __name__=='__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('host',type=Path)
    parser.add_argument('packages',type=Path)
    parser.add_argument('--count',type=int,default=32)
    parser.add_argument('--shapes',nargs='*',default=['ppp','pjp','jpj','pjpj','jjj','pjpjp'])
    parser.add_argument('--output',type=Path)
    parser.add_argument('--probe-opaque',action='store_true')
    a=parser.parse_args()
    host,packages=a.host.resolve(),a.packages.resolve()
    sys.path.insert(0,str(packages/'tools'))
    import psutil
    results=[]
    if a.probe_opaque: ring(host,packages,"jjj",16,psutil,True)
    for shape in a.shapes:
        results.append(ring(host,packages,shape,a.count,psutil))
        if a.output: cfg(a.output,results)
