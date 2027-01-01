"""One cross-heap cycle containing large native graphs, with a live edit during marking."""
import argparse
import math
import os
from pathlib import Path
import statistics
import sys
import tempfile
import time
from embedded_multi import Host, project, metrics, write, cfg
from embedded_cycles import PY_BASE, JS_BASE

PY=PY_BASE+"""
def build(n):
    x=make(7000)
    keep[0]=x
    x['rows']=[[i,None,None] for i in range(n)]
    y=rutis.call('target','link',x,n)
    x['rows'][-1][2]=y
    return humanize.intcomma(x['data']['i'])
def edit():
    x=keep[0]
    rows=x['rows']
    rows[0][1]=rows[-1][2]
    rows[-1][2]=None
    rows.append([1,2,3])
    raise ValueError('interrupted write')
def check():
    x=keep[0]
    assert x['rows'][0][1]['parent'] is x
    return humanize.intcomma(x['rows'][-2][0])
"""
JS=JS_BASE+"""
let hidden
exports.link=(x,n)=>{
    const y=make(major("7.7.2"))
    y.parent=x
    y.rows=Array.from({length:n},(_,i)=>({i,version:7}))
    hidden=()=>y
    return y
}
exports.inspect=()=>hidden().parent.data.i+hidden().rows.at(-1).i
exports.release=()=>{hidden=null;return true}
// Used only after baseline metrics. The old collector cannot retire a
// component larger than its fixed allocation, even at host shutdown.
exports.detach=()=>{const y=refs[0].deref();if(y)y.parent=null;return true}
"""

def pauses(path):
    phases={}
    for line in path.read_text().splitlines():
        phase,ns,_=line.split(',')
        if phase.startswith('@'): continue
        assert phase!='lost',line
        phases.setdefault(phase,[]).append(int(ns)/1e6)
    return {k:dict(count=len(v),total=round(sum(v),4),p50=round(statistics.median(v),4),
                   p95=round(sorted(v)[math.ceil(.95*len(v))-1],4),
                   p99=round(sorted(v)[math.ceil(.99*len(v))-1],4),max=round(max(v),4))
            for k,v in phases.items()}

def run(host,packages,psutil,n,out,baseline=False):
    with tempfile.TemporaryDirectory(prefix='rutis slices ') as tmp:
        d=Path(tmp)
        project(d,packages,{'source':('py',PY),'target':('js',JS)},{'source':['target']})
        log=(out.with_suffix('.csv') if out else d/'pause.csv').resolve()
        log.write_text('')
        os.environ['RUTIS_GC_LOG']=str(log)
        with Host(host.resolve(),d) as h:
            p=psutil.Process(h.proc.pid)
            before=metrics(p)
            start=time.perf_counter()
            assert h.call('source.build',n)=='7,000'
            build_ms=1000*(time.perf_counter()-start)
            built=metrics(p)
            deadline=time.monotonic()+5
            with log.open() as f:
                while time.monotonic()<deadline:
                    if 'cpython-trial,' in f.read(): break
                    time.sleep(.001)
                else: raise AssertionError(('no trial',h.diag[-6:]))
            start=time.perf_counter()
            assert 'interrupted write' in str(h.call('source.edit',error=True))
            edit_ms=1000*(time.perf_counter()-start)
            time.sleep(.65)
            assert h.call('source.check')==format(n-1,',')
            assert h.call('target.inspect')==7000+n-1
            assert h.call('source.clear')
            time.sleep(.75)
            assert h.call('source.alive')==1 and h.call('target.inspect')==7000+n-1
            held=metrics(p)
            assert h.call('target.release')
            start=time.perf_counter()
            while True:
                time.sleep(.55)
                live=[h.call('source.alive'),h.call('target.alive')]
                elapsed=time.perf_counter()-start
                if live==[0,0] or elapsed>(3 if baseline else 12): break
            after=metrics(p)
            if baseline:
                if any(live): assert h.call('target.detach')
            else:
                assert live==[0,0],(n,live,pauses(log),h.diag[-6:])
                write(d/'a'/'target.cjs',JS+'\nexports.updated=()=>major("8.0.0")')
                h.op('reload',refresh=['target'])
                assert h.call('target.updated')==8
        timings=pauses(log)
        if not baseline:
            assert timings['cpython-trial']['count']>10
            assert timings['v8-trial']['count']>2
        result=dict(objects_per_heap=n,build_ms=build_ms,edit_ms=edit_ms,
                    release_observed_ms=elapsed*1000,live=live,before=before,built=built,
                    held=held,after=after,phases=timings)
        if out: cfg(out,result)
        print(result,flush=True)

if __name__=='__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('host',type=Path)
    parser.add_argument('packages',type=Path)
    parser.add_argument('--count',type=int,default=120000)
    parser.add_argument('--output',type=Path)
    parser.add_argument('--baseline',action='store_true')
    a=parser.parse_args()
    sys.path.insert(0,str(a.packages/'tools'))
    import psutil
    run(a.host,a.packages,psutil,a.count,a.output,a.baseline)
