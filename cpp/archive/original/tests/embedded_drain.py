"""Measure native GC at scale without continually invalidating an idle trial."""
import argparse
import csv
import os
from pathlib import Path
import sys
import tempfile
import time

from embedded_multi import Host,project,metrics,cfg,write
from embedded_cycles import JS_BASE,PY_BASE
from embedded_slices import pauses

PY=PY_BASE+"""
import gc, crc32c
refs=[]
fired=set()
duplicates=0
def start(n):
    x=make(7000)
    keep[0]=x
    x['rows']=[]
    if nested_graph: x['nested']=[]
    return humanize.intcomma(x['data']['i'])
def grow(n):
    rows=keep[0]['rows']
    base=len(rows)
    rows.extend([i,None,None] for i in range(base,base+n))
    if nested_graph:
        nested=keep[0]['nested']
        for i in range(base,base+n,10):
            child={'i':i}
            item=[child,child,(i,)]
            child['parent']=item
            nested.append(item)
    return len(rows)
def record(i):
    def done(ref):
        global duplicates
        if i in fired: duplicates+=1
        fired.add(i)
    return done
def observe(n):
    items=keep[0].setdefault('weak',[])
    base=len(items)
    items.extend(set() for _ in range(n))
    refs.extend(weakref.ref(items[i],record(i)) for i in range(base,base+n))
    return len(items)
def link(w):
    x=keep[0]
    if not refs:
        x['weak']=[set() for _ in range(w)]
        refs.extend(weakref.ref(item,record(i)) for i,item in enumerate(x['weak']))
    assert len(refs)==w
    y=rutis.call('target','link',x,w)
    x['rows'][-1][2]=y
    return y['parent'] is x
def edit():
    x=keep[0]
    rows=x['rows']
    rows[0][1]=rows[-1][2]
    rows[-1][2]=None
    raise ValueError('interrupted write')
def check(n):
    x=keep[0]
    assert x['rows'][0][1]['parent'] is x
    assert x['rows'][-1][0]==n-1 and not fired and all(ref() is not None for ref in refs)
    if nested_graph:
        item=x['nested'][-1]
        assert item[0] is item[1] and item[1]['parent'] is item and item[2][0]==item[1]['i']
    return humanize.intcomma(n)
def status():
    return [len(marks),len(fired),duplicates,sum(ref() is not None for ref in refs)]
def ping():
    return crc32c.crc32c(b'123456789')
"""
JS=JS_BASE+"""
const {crc32}=require('@node-rs/crc32')
let hidden,rows,watches=[],duplicates=0
const fired=new Set()
const registry=new FinalizationRegistry(i=>{
    if(fired.has(i)) duplicates++
    fired.add(i)
})
exports.start=n=>{rows=new Array(n);return major('7.7.2')}
exports.grow=(start,count)=>{
    for(let i=start;i<start+count;i++) rows[i]={i,version:majorVersion}
    if(nestedGraph) for(let i=start;i<start+count;i+=10){
        const child={owner:rows[i]}
        rows[i].links=[child,child]
    }
    return start+count
}
const majorVersion=major('7.7.2')
exports.link=(x,w)=>{
    const y=make(majorVersion)
    y.parent=x
    y.rows=rows
    for(let i=0;i<w;i++){
        const obj=rows[Math.floor(i*rows.length/w)]
        watches.push(new WeakRef(obj))
        registry.register(obj,i)
    }
    rows=null
    hidden=()=>y
    return y
}
exports.inspect=()=>{
    if(fired.size || watches.some(r=>r.deref()===undefined)) throw Error('early release')
    if(nestedGraph){
        const first=hidden().rows[0]
        if(first.links[0]!==first.links[1]||first.links[0].owner!==first) throw Error('lost edge')
    }
    return hidden().parent.data.i+hidden().rows.at(-1).i
}
exports.status=()=>[exports.alive(),fired.size,duplicates,watches.reduce((n,r)=>n+!!r.deref(),0)]
exports.release=()=>{hidden=null;return true}
exports.ping=()=>crc32(Buffer.from('123456789'))
"""

def run(host,packages,out,n,w,base,psutil,complex_graph=False,require_v4=False,
        require_v5=False,interrupt=False,batch_setup=False,require_v6=False,require_v7=False):
    require_v6 |= require_v7
    require_v5 |= interrupt or require_v6
    interrupt_ms=None
    require_v4 |= require_v5
    with tempfile.TemporaryDirectory(prefix='rutis drain ') as tmp:
        d=Path(tmp)
        py_src="nested_graph="+repr(complex_graph)+"\n"+PY
        js_src="const nestedGraph="+str(complex_graph).lower()+";\n"+JS
        if batch_setup:
            # Keep an identical graph and callback body. Only spread the
            # initial JS registrations across calls, as on Python's side.
            js_src=js_src.replace('for(let i=0;i<w;i++){','for(let i=watches.length;i<w;i++){')
            js_src+="""
exports.observe=(end,w)=>{
    for(let i=watches.length;i<end;i++){
        const obj=rows[Math.floor(i*rows.length/w)]
        watches.push(new WeakRef(obj))
        registry.register(obj,i)
    }
    return watches.length
}
"""
        project(d,packages,{'source':('py',py_src),'target':('js',js_src)},{'source':['target']})
        log=out.with_suffix('.csv').resolve()
        log.write_text('')
        os.environ['RUTIS_GC_LOG']=str(log)
        stats={}
        with Host(host.resolve(),d) as h,log.open() as events:
            p=psutil.Process(h.proc.pid)
            def stamp(phase):
                stats[phase]=dict(**metrics(p),ms=round((time.monotonic()-start)*1000,3))
                print(phase,stats[phase],flush=True)
            def until(name,count,timeout=90):
                end=time.monotonic()+timeout
                while time.monotonic()<end:
                    for line in events:
                        if line.startswith(name+','):
                            count-=1
                            if not count: return
                    assert h.proc.poll() is None,(name,h.diag[-8:])
                    time.sleep(.002)
                raise TimeoutError((name,count,h.diag[-5:]))
            start=time.monotonic()
            stamp('before')
            assert h.call('source.start',n)=='7,000' and h.call('target.start',n)==7
            for i in range(0,n,200000):
                batch=min(n-i,200000)
                assert h.call('source.grow',batch)==h.call('target.grow',i,batch)==i+batch
            stamp('built')
            # Bound the number of GC instrumentation events per request
            # when almost every row has a weak observer.
            if w>65536:
                for i in range(0,w,65536):
                    assert h.call('source.observe',min(65536,w-i))==min(i+65536,w)
            if batch_setup:
                for i in range(0,w,65536):
                    end=min(i+65536,w)
                    assert h.call('target.observe',end,w)==end
            assert h.call('source.link',w)
            until('cpython-trial',1)
            edit=time.monotonic()
            assert 'interrupted write' in str(h.call('source.edit',error=True))
            edit_ms=(time.monotonic()-edit)*1000
            events.read()
            until('joint',1)
            assert h.call('source.check',n)==format(n,',')
            assert h.call('target.inspect')==7000+n-1
            assert h.call('source.clear')
            events.read()
            until('joint',1)
            assert h.call('source.status')==[1,0,0,w]
            assert h.call('target.inspect')==7000+n-1
            stamp('held')
            events.read()
            release_offset=log.stat().st_size
            release=time.monotonic()
            assert h.call('target.release')
            if interrupt:
                # This is a separate adversarial run. Enter JS after part of
                # the log has been built but before publication. Acknowledge
                # cancellation and check *every* target through WeakRef.
                until('@v8-detached',32)
                read_start=time.monotonic()
                visible=h.call('target.status')
                interrupt_ms=(time.monotonic()-read_start)*1000
                assert visible[1:]==[0,0,w],visible
                events.read()
            until('drain',2)
            drain_ms=(time.monotonic()-release)*1000
            stamp('disconnected')
            # Wait for the actual completion signal, without polling strong
            # references into existence while marking. Time a real service job.
            t=time.monotonic()
            assert h.call('source.ping')==3808858755
            ping_ms=(time.monotonic()-t)*1000
            assert h.call('target.ping')==3421780262
            if not base:
                if 'python-dispose,' not in log.read_text(): until('python-dispose',1,10)
            samples=[]
            while True:
                py=h.call('source.status')
                js=h.call('target.status')
                dt=time.monotonic()-release
                samples.append([round(dt*1000,2),py,js])
                assert py[2]==js[2]==0
                if py==js==[0,w,0,0]:break
                if dt>drain_ms/1000+(60 if w>65536 else 12):
                    if base:break
                    raise AssertionError((samples[-4:],h.diag[-5:]))
                time.sleep(.03)
            # The Python completion event includes references with no weak
            # observers. Wait until the detached array was actually freed.
            if not base:
                if '@python-empty,' not in log.read_text(): until('@python-empty',1,10)
                if b'@v8-empty,' not in log.read_bytes()[release_offset:]: until('@v8-empty',1,10)
            stamp('reclaimed')
            assert py[0]==js[0]==0 and py[3]==js[3]==0
            write(d/'a'/'target.cjs','broken syntax {')
            assert h.op('reload',refresh=['target'],error=True)
            assert h.call('target.ping')==3421780262
            write(d/'a'/'target.cjs',js_src+'\nexports.updated=()=>major("8.1.0")')
            h.op('reload',refresh=['target'])
            assert h.call('target.updated')==8
            stamp('reloaded')
        counters={}
        with log.open(newline='') as f:
            for name,v,tid in csv.reader(f):
                if name.startswith('@'): counters.setdefault(name,[]).append(int(v))
        if not base:
            assert sum(counters.get('@python-weak',[]))==w
            assert max(counters['@python-weak'])<=128
            assert '@v8-pretrace' in counters and '@v8-empty' in counters
            assert max(counters.get('@v8-pages',[0]))<=16
        if require_v4:
            assert sum(counters['@python-spent'])==w
            assert '@v8-staged' in counters
            assert '@v8-confirm' in counters and sum(counters['@v8-retired'])>=w  # also includes host proxies
            assert max(counters['@v8-retired'])<=128
            if complex_graph: assert sum(counters['@python-shared'])==(n+9)//10
        if require_v5:
            detached=counters['@v8-detached']
            checked=counters['@v8-rechecked']
            assert max(detached)<=2048 and max(checked)<=2048
            assert max(counters['@v8-log-freed'])<=8
            if '@v8-delayed' in counters: assert max(counters['@v8-delayed'])<=32
            published=sum(counters['@v8-committed'])
            restored=sum(counters.get('@v8-rollback',[]))
            rescued=sum(counters.get('@v8-rescued',[]))
            assert sum(detached)==published+restored+rescued
            assert published<=sum(checked)<=sum(detached)
            if w>=1000000:
                assert published>=w and len(checked)>1 and len(detached)>1
                assert '@v8-delayed' in counters
            if interrupt:
                assert restored>=32
                # An observer read only drops a temporary view of a scalar
                # dictionary. The read must not request a whole Python GC.
                with log.open('rb') as trace:
                    trace.seek(release_offset)
                    assert b'python-cycle,' not in trace.read()
        if require_v6:
            if w>=1000000:
                assert sum(counters['@v8-young-incremental'])>0
                assert sum(counters['@v8-set-published'])>0
                assert max(counters['@v8-set-entries'])<=2048
                assert 0<sum(counters['@v8-bitmap-confirmed'])<=published
            if interrupt:
                assert sum(counters['@v8-undo-step'])>0
                assert sum(counters['@v8-remark-start'])>0
                assert 'v8-resume-gate' in pauses(log)
                assert max(counters['@v8-rollback'])<=2048
        if require_v7:
            assert max(counters.get('@v8-max-pages',[0]))<=4
            assert max(counters.get('@v8-commit-bytes',[0]))<=256*1024
            if w>=1000000:
                assert sum(counters['@v8-commit-bytes'])>=20*1024*1024
                assert sum(counters['@v8-adopted'])>0
                assert sum(counters['@v8-precise-roots'])>0
                assert '@v8-fix-us' in counters
                if interrupt:
                    assert sum(counters.get('@v8-remark-step',[])+counters.get('@v8-remark-assist',[]))>0
        result=dict(n=n,weak=w,interrupt_ms=interrupt_ms,complex_graph=complex_graph,baseline=base,interrupt=interrupt,batch_setup=batch_setup,edit_ms=edit_ms,drain_ms=drain_ms,ping_ms=ping_ms,
                    samples=samples,metrics=stats,release_offset=release_offset,phases=pauses(log),counters=counters)
        cfg(out,result)
        print('PASS',n,w,py,js,flush=True)

if __name__=='__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('host',type=Path)
    parser.add_argument('packages',type=Path)
    parser.add_argument('output',type=Path)
    parser.add_argument('--count',type=int,default=1000000)
    parser.add_argument('--weak',type=int,default=16384)
    parser.add_argument('--baseline',action='store_true')
    parser.add_argument('--complex',action='store_true')
    parser.add_argument('--require-v4',action='store_true')
    parser.add_argument('--require-v5',action='store_true')
    parser.add_argument('--require-v6',action='store_true')
    parser.add_argument('--require-v7',action='store_true')
    parser.add_argument('--interrupt',action='store_true')
    parser.add_argument('--batch-setup',action='store_true')
    a=parser.parse_args()
    if a.interrupt: assert a.weak>=131072
    if a.complex: assert a.count>=40960
    assert a.count>=a.weak>=4096
    sys.path.insert(0,str(a.packages.resolve()/'tools'))
    import psutil
    run(a.host,a.packages,a.output,a.count,a.weak,a.baseline,psutil,a.complex,a.require_v4,a.require_v5,a.interrupt,a.batch_setup,a.require_v6,a.require_v7)
