"""Actual CPython dict -> JS object -> Python dict cycles. No manual GC or views."""
import argparse
from pathlib import Path
import sys
import tempfile
import time
from embedded_graphs import Host, cfg, project, sample

PY_BASE="""
import weakref, humanize
import rutis
class Mark: pass
marks=weakref.WeakSet()
keep={}
def make(i):
    marker=Mark()
    marks.add(marker)
    return {'data':{'i':i},'marker':marker}
def alive(): return len(marks)
def clear():
    keep.clear()
    return True
"""
JS_BASE="""
const {major}=require('semver')
const refs=[]
const keep=new Map()
function make(i){
    const x={data:{i}}
    refs.push(new WeakRef(x))
    return x
}
exports.alive=()=>refs.reduce((n,r)=>n+(r.deref()?1:0),0)
exports.clear=()=>{keep.clear();return true}
"""
PY_SOURCE=PY_BASE+"""
def build(start,n):
    for i in range(start,start+n):
        a=make(i)
        a['self']=a
        b=rutis.call('sink','link',a,i)
        assert b is a['peer'] and b['parent'] is a
        assert b['data']['i']==i
        if i==0: keep[i]=a
    return n
def check():
    a=keep[0]
    b=a['peer']
    assert b['parent'] is a
    b['data']['i']=12345
    return humanize.intcomma(a['peer']['data']['i'])
"""
JS_SINK=JS_BASE+"""
exports.link=(a,i)=>{
    const b=make(i)
    b.parent=a
    a.peer=b
    if(a.peer!==b || a.self!==a || b.parent!==a) throw Error('JS reference lost')
    if(i===1) keep.set(1,b)
    return b
}
exports.check=()=>{
    const b=keep.get(1)
    if(b.parent.peer!==b || b.parent.data.i!==1) throw Error('live JS root lost')
    return major('7.2.1')
}
"""
JS_SOURCE=JS_BASE+"""
exports.build=(start,n)=>{
    for(let i=start;i<start+n;i++) {
        const a=make(i)
        a.self=a
        const b=rutis.call('sink','link',a,i)
        if(a.peer!==b || b.parent!==a || b.data.i!==i) throw Error('JS link lost')
        if(i===0) keep.set(i,a)
    }
    return n
}
exports.check=()=>{
    const a=keep.get(0)
    if(a.peer.parent!==a) throw Error('live source lost')
    a.peer.data.i=12345
    if(a.peer.data.i!==12345) throw Error('write lost')
    return major('7.2.1')
}
"""
PY_SINK=PY_BASE+"""
def link(a,i):
    b=make(i)
    b['parent']=a
    a['peer']=b
    assert a['peer'] is b and a['self'] is a and b['parent'] is a
    if i==1: keep[i]=b
    return b
def check():
    b=keep[1]
    assert b['parent']['peer'] is b and b['parent']['data']['i']==1
    return humanize.intcomma(12345)
"""
def run(host,packages,lang,n,psutil):
    with tempfile.TemporaryDirectory(prefix='rutis mixed ') as tmp:
        d=Path(tmp)
        py=lang=='py'
        project(d,packages,lang,PY_SOURCE if py else JS_SOURCE,JS_SINK if py else PY_SINK,None)
        with Host(host,d) as h:
            p=psutil.Process(h.proc.pid)
            def stats():
                t=p.cpu_times()
                return dict(cpu_ms=(t.user+t.system)*1000,**sample(p))
            probes=[]
            def wait(expected):
                start=time.perf_counter()
                while True:
                    time.sleep(.15)
                    actual=[h.call(key+'.alive') for key in ('source','sink')]
                    elapsed=round((time.perf_counter()-start)*1000,2)
                    probes.append(dict(expected=expected,actual=actual,ms=elapsed,**stats()))
                    if actual==[expected,expected]:return elapsed
                    assert elapsed<5000,(lang,probes[-3:],h.diag[-5:])
            before=stats()
            start=time.perf_counter()
            points=[]
            for i in range(0,n,40):
                count=min(40,n-i)
                assert h.call('source.build',i,count)==count
                points.append(stats())
            total_ms=round((time.perf_counter()-start)*1000,2)
            wait(2)
            assert h.call('source.check')==('12,345' if py else 7)
            assert h.call('sink.check')==(7 if py else '12,345')
            assert h.call('source.clear')
            wait(1)
            assert h.call('sink.check')==(7 if py else '12,345')
            assert h.call('sink.clear')
            wait(0)
            after=stats()
            print(lang,n,total_ms,before,after,'probes',[(i['actual'],i['ms']) for i in probes],flush=True)
            return dict(lang=lang,count=n,before=before,points=points,after=after,
                        probes=probes,build_ms=total_ms)

if __name__=='__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('host',type=Path)
    parser.add_argument('packages',type=Path)
    parser.add_argument('--count',type=int,default=80)
    parser.add_argument('--output',type=Path)
    a=parser.parse_args()
    sys.path.insert(0,str(a.packages.resolve()/'tools'))
    import psutil
    data=[]
    for lang in ['py','js']:
        data.append(run(a.host.resolve(),a.packages.resolve(),lang,a.count,psutil))
        if a.output:cfg(a.output,data)
