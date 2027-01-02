"""Compare the typed host with the last embedded JSON host on identical inputs."""
import argparse
import math
from pathlib import Path
from statistics import median
import sys
import tempfile
import time
import zlib

from embedded import Host, cfg, project, write

# Measure inside the calling plugin. One outer command returns all samples.
# Use distinct inputs so reusing the previous package result cannot pass.
PY = '''
import base64, rutis, time
def small(size,repeats):
    rows=[[str(i%10)+".2.1"] for i in range(500)]
    samples=[]
    for _ in range(repeats):
        if size==1:
            out=[]
            for row in rows:
                start=time.perf_counter_ns()
                x=rutis.call("versions","major",*row)
                samples.append(time.perf_counter_ns()-start)
                out.append(x)
        else:
            start=time.perf_counter_ns()
            out=rutis.call_many("versions","major",rows)
            samples.append(time.perf_counter_ns()-start)
        if out!=[i%10 for i in range(500)]: raise ValueError("major mismatch")
    return samples
def prepare(n,mode):
    global data
    data=rutis.buffer(n) if mode=="shared" else bytearray(n)
    # Fill without allocating a second payload.
    block=b"a"*min(n,65536)
    for start in range(0,n,len(block)):
        data[start:start+len(block)]=block[:n-start]
    return len(data)
def large(mode,repeats):
    samples=[]
    checks=[]
    for _ in range(repeats):
        start=time.perf_counter_ns()
        x=base64.b64encode(data).decode("ascii") if mode=="json" else data
        checksum=rutis.call("sink","digest",x)
        samples.append(time.perf_counter_ns()-start)
        checks.append(checksum)
    return [samples,checks]
'''
JS = '''
exports.small=(size,repeats)=>{
    const rows=Array.from({length:500},(_,i)=>[3000+i])
    const samples=[]
    for(let j=0;j<repeats;j++){
        let out=[]
        if(size===1) {
            for(const row of rows) {
                const start=process.hrtime.bigint()
                const x=rutis.call("words","intcomma",...row)
                samples.push(Number(process.hrtime.bigint()-start))
                out.push(x)
            }
        } else {
            const start=process.hrtime.bigint()
            out=rutis.callMany("words","intcomma",rows)
            samples.push(Number(process.hrtime.bigint()-start))
        }
        if(out.length!==500 || out.some((x,i)=>x!=="3,"+String(i).padStart(3,"0")))
            throw Error("intcomma mismatch")
    }
    return samples
}
let data
exports.prepare=(n,mode)=>{
    data=mode==="shared"?rutis.buffer(n):Buffer.alloc(n)
    data.fill(97)
    return data.length
}
exports.large=(mode,repeats)=>{
    const samples=[],checks=[]
    for(let i=0;i<repeats;i++){
        const start=process.hrtime.bigint()
        const x=mode==="json"?data.toString("base64"):data
        const checksum=rutis.call("sink","digest",x)
        samples.push(Number(process.hrtime.bigint()-start))
        checks.push(checksum)
    }
    return [samples,checks]
}
'''
PY_SINK = '''
import base64, crc32c
def digest(data):
    if isinstance(data,str): data=base64.b64decode(data)
    elif not isinstance(data,memoryview): raise TypeError("missing view")
    return crc32c.crc32c(data)
'''
JS_SINK = '''
const {crc32}=require("@node-rs/crc32")
exports.digest=x=>crc32(typeof x==="string"?Buffer.from(x,"base64"):x)
'''

def resources(p):
    m=p.memory_info()
    cpu=p.cpu_times()
    return dict(rss_mib=round(m.rss/2**20,3),private_mib=round(m.private/2**20,3),
                peak_mib=round(m.peak_wset/2**20,3),cpu_ms=(cpu.user+cpu.system)*1000,
                threads=p.num_threads())

def profile(h,p,key,*args):
    before=resources(p)
    start=time.perf_counter_ns()
    result=h.call(key,*args)
    wall=(time.perf_counter_ns()-start)/1e6
    after=resources(p)
    return result,dict(before=before,after=after,wall_ms=round(wall,4),
                       cpu_ms=round(after['cpu_ms']-before['cpu_ms'],4))

def setup(d,packages):
    doc=project(d,packages)
    for lang,key,file,code in [('py','words','pyflow.py',PY),('js','versions','jsflow.cjs',JS)]:
        doc['runtimes'][lang+'pkg']['modules'][key]['batch']=True
        write(d/'a'/file,code)
    cfg(d/'rutis.json',doc)
    return doc

def small(exe,d,psutil,mode,launch,batch_cpu=False):
    with Host(exe,d) as h:
        p=psutil.Process(h.proc.pid)
        assert not p.children()
        for lang in ('py','js'):
            for size in ((500,) if batch_cpu else (1,500)):
                method=lang+'flow.small'
                h.call(method,size,1)
                for i in range(5):
                    repeats=100 if batch_cpu else (2 if size==1 else 10)
                    times,stats=profile(h,p,method,size,repeats)
                    assert len(times)==repeats*(500//size)
                    yield dict(mode=mode,launch=launch,lang=lang,size=size,samples_ns=times,**stats)

def large(exe,d,doc,psutil,mode,lang,launch,checksum,reuse_rounds=5):
    target='js' if lang=='py' else 'py'
    write(d/'a/sink.py',PY_SINK)
    write(d/'a/sink.cjs',JS_SINK)
    entry='sink' if target=='py' else './sink.cjs'
    doc['runtimes'][target+'pkg']['modules']['sink']={'root':'a','module':entry}
    doc['rows']=[{'id':'sink','name':target+'pkg:sink'},
                 {'id':'source','name':lang+'pkg:'+lang+'flow','inject':['sink']}]
    cfg(d/'rutis.json',doc)
    with Host(exe,d) as h:
        p=psutil.Process(h.proc.pid)
        assert not p.children()
        for n in [65536,1048576,8388608]:
            expected=checksum(b'a'*n)
            assert h.call(lang+'flow.prepare',n,mode)==n
            assert h.call(lang+'flow.large',mode,1)[1]==[expected]
            repeats=10 if n<8388608 else 5
            (times,checks),stats=profile(h,p,lang+'flow.large',mode,repeats)
            assert checks==[expected]*repeats
            yield dict(mode=mode,launch=launch,lang=lang,size=n,samples_ns=times,
                       checksum=expected,**stats)
        # Reuse the same allocation. Longer intervals make the Windows CPU
        # counters meaningful and exercise view finalizers under GC pressure.
        if mode in ('shared','auto'):
            for i in range(reuse_rounds):
                (times,checks),stats=profile(h,p,lang+'flow.large',mode,100)
                assert checks==[expected]*100
                yield dict(mode='reuse',launch=launch,lang=lang,size=n,samples_ns=times,
                           checksum=expected,**stats)

def report(results):
    for key in ['small','large']:
        for lang,mode,size in sorted({(v['lang'],v['mode'],v['size']) for v in results[key]}):
            rows=[v for v in results[key] if (v['lang'],v['mode'],v['size'])==(lang,mode,size)]
            ts=sorted(t/1e3 for r in rows for t in r['samples_ns'])
            print(key,lang,mode,size,len(ts),'median_us',round(median(ts),3),
                  'p95_us',round(ts[math.ceil(.95*len(ts))-1],3),
                  'peak_MiB',median(r['after']['peak_mib'] for r in rows),
                  'CPU_ms',round(sum(r['cpu_ms'] for r in rows),3))

def main():
    parser=argparse.ArgumentParser()
    for name in ['host','packages','output']:
        parser.add_argument(name,type=Path)
    previous=parser.add_mutually_exclusive_group()
    previous.add_argument('--before',type=Path,help='previous host with JSON bridge')
    previous.add_argument('--before-typed',type=Path,help='previous host that copies native bytes')
    parser.add_argument('--runs',type=int,default=5)
    modes_group=parser.add_mutually_exclusive_group()
    modes_group.add_argument('--stress',action='store_true',help='native buffers, 10,000 extra calls per direction')
    modes_group.add_argument('--batch-cpu',action='store_true',help='measure batches over longer CPU sampling intervals')
    a=parser.parse_args()
    packages=a.packages.resolve()
    sys.path[:0]=[str(packages/'tools'),str(packages/'a')]
    import psutil, crc32c
    hosts={'typed':a.host.resolve()}
    if a.before:
        hosts['json']=a.before.resolve()
    if a.before_typed:
        hosts['copy']=a.before_typed.resolve()
    results={'small':[],'large':[]}
    for launch in range(a.runs):
        with tempfile.TemporaryDirectory(prefix='rutis typed ') as tmp:
            d=Path(tmp)
            doc=setup(d,packages)
            order=1 if launch%2==0 else -1
            for mode in ([] if a.stress else list(hosts)[::order]):
                print(launch,'small',mode,flush=True)
                results['small'].extend(small(hosts[mode],d,psutil,mode,launch,a.batch_cpu))
                cfg(a.output,results)
            if a.batch_cpu:
                continue
            modes=['auto','shared']+[k for k in hosts if k!='typed']
            if a.stress:
                modes=['auto']
            for mode in (modes[launch%len(modes):]+modes[:launch%len(modes)]):
                for lang,fn in [('py',zlib.crc32),('js',crc32c.crc32c)]:
                    print(launch,'large',mode,lang,flush=True)
                    exe=hosts.get(mode,hosts['typed'])
                    results['large'].extend(large(exe,d,doc,psutil,mode,lang,launch,fn,
                                                 100 if a.stress else 0))
                    cfg(a.output,results)
    report(results)

if __name__=='__main__':
    main()
