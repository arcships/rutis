"""Sparse vs dense access in real plugins. Input construction and stdio are outside samples."""
import argparse
import math
import sys
import tempfile
import time
import zlib
from pathlib import Path
from statistics import median

sys.path.insert(0,str(Path(__file__).resolve().parents[1]/'tests'))
from embedded_graphs import Host, cfg, project, GC_JS
from embedded_typed import resources

PY_SOURCE = """
import rutis,time,weakref,gc
class Marker: pass
tracked=weakref.WeakSet()
def survivors():
    global data
    data=None
    gc.collect()
    return len(tracked)
def prepare(mode,n):
    global data
    if mode in ('string','full','direct'): data='7.6.5'+'x'*(n-5)
    if mode=='small': data={'version':'7.6.5','number':7000}
    if mode=='sparse':
        data={'rows':[{'version':'7.6.5','number':7000+i} for i in range(n)]}
    if mode in ('dense','one'): data=list(range(n))
    if mode=='cycle':
        leaf={'version':'7.6.5'}
        data={'left':leaf,'right':leaf}
        data['self']=data
        data['marker']=Marker()
        tracked.add(data['marker'])
    return True
def run(mode,n,steps,crc):
    samples=[]
    for i in range(steps):
        j=(i*67)%n
        if mode=='cycle': prepare(mode,n)
        start=time.perf_counter_ns()
        answer=rutis.call('sink',mode,data,j)
        samples.append(time.perf_counter_ns()-start)
        expected=7+(n if mode=='string' else 7000+j if mode=='sparse' else n*(n-1)//2 if mode=='dense' else 0)
        if mode=='one': expected=7+j
        if mode in ('full','direct'): expected=crc
        if answer!=expected: raise ValueError((mode,answer,expected))
    return samples
"""
JS_SOURCE = GC_JS + """
let data
const tracked=[]
exports.survivors=async()=>{
    data=null
    await new Promise(r=>setImmediate(r))
    collect()
    return tracked.filter(x=>x.deref()).length
}
exports.prepare=(mode,n)=>{
    if(mode==='string' || mode==='full') data='7.6.5'+'x'.repeat(n-5)
    if(mode==='small') data={version:'7.6.5',number:7000}
    if(mode==='sparse') data={rows:Array.from({length:n},(_,i)=>({version:'7.6.5',number:7000+i}))}
    if(mode==='dense'||mode==='one') data=Array.from({length:n},(_,i)=>i)
    if(mode==='cycle'){
        const leaf={number:7000}
        data={left:leaf,right:leaf}
        data.self=data
        tracked.push(new WeakRef(data))
    }
    return true
}
exports.run=(mode,n,steps,crc)=>{
    const samples=[]
    for(let i=0;i<steps;i++){
        const j=(i*67)%n
        if(mode==='cycle') exports.prepare(mode,n)
        const start=process.hrtime.bigint()
        const answer=rutis.call('sink',mode,data,j)
        samples.push(Number(process.hrtime.bigint()-start))
        const expected=mode==='full'?crc:mode==='string' ? '7,000:'+n :
            (mode==='one'?7000+j:mode==='sparse'?7000+j:mode==='dense'?n*(n-1)/2:7000).toLocaleString("en-US")
        if(answer!==expected) throw Error(mode+' '+answer+' vs '+expected)
    }
    return samples
}
"""
JS_SINK = GC_JS + """
exports.gcProbe=async()=>{await new Promise(r=>setImmediate(r));collect();return true}
const {major}=require("semver")
const {crc32}=require('@node-rs/crc32')
exports.full=x=>crc32(Buffer.from(x,'utf8'))
exports.direct=x=>crc32(x)
exports.string=x=>major(x.slice(0,5))+x.length
exports.small=x=>major(x.version)
exports.sparse=(x,j)=>{const row=x.rows[j];return major(row.version)+row.number}
exports.one=(x,j)=>major('7.6.5')+x[j]
exports.dense=x=>{
    let total=0
    for(let i=0,n=x.length;i<n;i++) total+=x[i]
    return major('7.6.5')+total
}
exports.cycle=x=>{
    if(x.self!==x || x.left!==x.right) throw Error("alias lost")
    return major(x.right.version)
}
exports.stats=()=>rutis.viewStats?.()||null
"""
PY_SINK = """
import humanize,gc,crc32c
def full(x,j): return crc32c.crc32c(x.encode('utf8'))
def gcProbe():
    gc.collect()
    return True
def string(x,j): return humanize.intcomma(int(x[0])*1000)+':'+str(len(x))
def small(x,j): return humanize.intcomma(x['number'])
def sparse(x,j): return humanize.intcomma(x['rows'][j]['number'])
def one(x,j): return humanize.intcomma(7000+x[j])
def dense(x,j): return humanize.intcomma(sum(x))
def cycle(x,j):
    assert x['self'] is x and x['left'] is x['right']
    return humanize.intcomma(x['right']['number'])
"""

def measure(host,packages,psutil,lang,view,mode,n,steps,groups,launch):
    with tempfile.TemporaryDirectory(prefix='rutis graph bench ') as tmp:
        d=Path(tmp)
        py=lang=='py'
        project(d,packages,lang,PY_SOURCE if py else JS_SOURCE,JS_SINK if py else PY_SINK,view)
        with Host(host,d) as h:
            p=psutil.Process(h.proc.pid)
            assert not p.children()
            assert h.call('source.prepare',mode,n)
            crc=None
            if mode in ('full','direct'):
                import crc32c
                crc=(zlib.crc32 if py else crc32c.crc32c)(b'7.6.5'+b'x'*(n-5))
            h.call('source.run',mode,n,min(steps,5),crc)
            samples=[]
            metrics=[resources(p)]
            start=time.perf_counter()
            for _ in range(groups):
                chunk=h.call('source.run',mode,n,steps,crc)
                assert len(chunk)==steps
                samples.extend(chunk)
                metrics.append(resources(p))
            wall=round((time.perf_counter()-start)*1000,3)
            counters=h.call('sink.stats') if py and mode in ('string','full','direct') and view is not False else None
            if counters is not None:
                assert sum(counters)==steps*groups+min(steps,5)
            remaining=[]
            if mode=='cycle':
                for _ in range(3):
                    assert h.call('sink.gcProbe')
                    remaining.append(h.call('source.survivors'))
                    if not remaining[-1]: break
                assert remaining[-1]==0,remaining
            return dict(survivors=remaining,after_gc=resources(p),lang=lang,mode=mode,view=view,n=n,launch=launch,samples_ns=samples,
                        cpu_ms=round(metrics[-1]['cpu_ms']-metrics[0]['cpu_ms'],3),metrics=metrics,
                        wall_ms=wall,external_and_copied=counters)

def summarize(data):
    for case in dict.fromkeys((r['lang'],r['mode'],r['view']) for r in data):
        rows=[r for r in data if (r['lang'],r['mode'],r['view'])==case]
        samples=sorted(x for r in rows for x in r['samples_ns'])
        p95=samples[math.ceil(.95*len(samples))-1]
        print(*case,len(samples),'median/P95 us',round(median(samples)/1000,2),round(p95/1000,2),
              'peak MiB',round(median(r['metrics'][-1]['peak_mib'] for r in rows),2),
              'cpu ms',median(r['cpu_ms'] for r in rows),flush=True)

if __name__=='__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('host',type=Path)
    parser.add_argument('packages',type=Path)
    parser.add_argument('output',type=Path)
    parser.add_argument('--before',type=Path)
    parser.add_argument('--launches',type=int,default=3)
    parser.add_argument('--direct',action='store_true',help='pass strings to npm crc32 directly')
    parser.add_argument('--stress',type=int,default=0,help='number of extra 100-call cycle groups')
    a=parser.parse_args()
    sys.path[:0]=[str(a.packages.resolve()/'tools'),str(a.packages.resolve()/'a')]
    import psutil
    data=[]
    cases=[('small',1,200,5),('sparse',4096,4,5),('dense',256,5,5),('string',1048576,20,5),('full',1048576,15,5)]
    if a.direct: cases=[('direct',1048576,15,5)]
    if a.stress: cases=[('cycle',1,100,a.stress)]
    for launch in range(a.launches):
        for lang in (['py'] if a.direct else ['py','js']):
            for case in cases:
                for view in ([True] if a.stress else [bool(launch%2),not launch%2]):
                    exe=a.host if view or not a.before else a.before
                    result=measure(exe.resolve(),a.packages.resolve(),psutil,lang,view,*case,launch)
                    data.append(result)
                    summarize([result])
                    cfg(a.output,data)
    print('all launches')
    summarize(data)
