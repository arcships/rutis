"""Check lazy graph access, native cycles and retirement of the original VM."""
import argparse
import shutil
import sys
import tempfile
import time
from pathlib import Path
from embedded_packages import Host, cfg, write
from embedded_ownership import sample

GC_JS = """
require('v8').setFlagsFromString('--expose_gc')
const collect=require('vm').runInNewContext('gc')
"""
SOURCE_PY = """
import rutis, gc, weakref
class Sentinel: pass
def send(i):
    global tracker
    leaf={'count':i,'version':'7.6.5'}
    root={'left':leaf,'right':leaf,'items':[leaf,1],'secret':Sentinel(),
          'text':'猫'*40000,'remove':True}
    root['self']=root
    tracker=weakref.ref(root['secret'])
    back=rutis.call('sink','keep',root,leaf,root['items'])
    assert back is root and leaf['count']==i+1 and root['items'][2] is root
    assert root['new']['link'] is root and 'remove' not in root
    root['later']=i+3
    return True
def sizes():
    for n in (0,1,31,32,33,511,512,513,4096):
        obj={str(i):i for i in range(n)}
        data=list(range(n))
        answer=rutis.call('sink','change',obj,data)
        assert answer is obj and obj['changed']==7 and data[-1]==7
        if n>4: assert data[3]==99
    return True
def strategies():
    raw=list(range(1024))
    small={'n':3}
    dense=list(range(256))
    assert rutis.call('sink','numeric',[-2**31,2**31-1]*16)
    assert rutis.call('sink','mixed',[-0.0, 1.125, 2**63, True]*8)
    answer=rutis.call('sink','medium',small,dense)
    assert small['n']==4 and dense[0]==1
    assert rutis.call('sink','walk',raw)==123
    assert raw[4]==123
    raw[4]=200
    assert rutis.call('sink','pick',raw)==200
    return answer
def dead():
    gc.collect()
    return tracker() is None
def strings():
    return rutis.call_view('sink','strings','a'*1000,'ä'*1000,'猫'*1000,'🐈'*1000)
def edge():
    x={'key':1}
    x['self']=x
    y=rutis.call('sink','edge',x)
    return y['back'] is x
"""
SOURCE_JS = GC_JS + """
let tracker
exports.send=i=>{
    const leaf={count:i,version:'7.6.5'}
    const root={left:leaf,right:leaf,items:[leaf,1],text:'猫'.repeat(40000),remove:true}
    root.self=root
    Object.defineProperty(root,'secret',{get(){throw Error('eager getter')},enumerable:true})
    tracker=new WeakRef(root)
    const back=rutis.call('sink','keep',root,leaf,root.items)
    if(back!==root || leaf.count!==i+1 || root.items[2]!==root ||
       root.new.link!==root || 'remove' in root) throw Error('broken identity')
    root.later=i+3
    return true
}
exports.sizes=()=>{
    for(const n of [0,1,31,32,33,511,512,513,4096]){
        const data=Array.from({length:n},(_,i)=>i)
        const obj=Object.fromEntries(data.map(i=>[String(i),i]))
        const answer=rutis.call('sink','change',obj,data)
        if(answer!==obj || obj.changed!==7 || data.at(-1)!==7 || (n>4 && data[3]!==99))
            throw Error('size-dependent mutation '+n)
    }
    return true
}
exports.strategies=()=>{
    const raw=Array.from({length:1024},(_,i)=>i)
    const small={n:3},dense=raw.slice(0,256)
    if(!rutis.call('sink','numeric',Array.from({length:32},(_,i)=>i%2?2147483647:-2147483648)))
        throw Error('integer mismatch')
    if(!rutis.call('sink','mixed',Array.from({length:32},(_,i)=>[-0,1.125,1n<<63n,true][i%4])))
        throw Error('numeric fallback mismatch')
    let hits=0
    const record={['__proto__']:'data','1':'one',ok:true,n:null,z:-0}
    Object.defineProperty(record,'hidden',{value:123,enumerable:false})
    if(rutis.call('sink','record',record)!==record || record.ok!==false)
        throw Error('record identity lost')
    const accessor={n:7,get bad(){hits++;return 8}}
    if(rutis.call('sink','first',accessor)!==7 || hits!==0) throw Error('record getter')
    const guarded=dense.slice()
    Object.defineProperty(guarded,12,{get(){hits++;return 12}})
    if(rutis.call('sink','prefix',guarded)!==3 || hits!==0) throw Error('speculative getter')
    const answer=rutis.call('sink','medium',small,dense)
    if(small.n!==4 || dense[0]!==1) throw Error('lost write')
    if(rutis.call('sink','walk',raw)!==123 || raw[4]!==123) throw Error('lost write')
    raw[4]=200
    if(rutis.call('sink','pick',raw)!==200) throw Error('stale window')
    return answer
}
exports.dead=async()=>{await new Promise(r=>setImmediate(r));collect();return !tracker.deref()}
exports.strings=()=>rutis.callView('sink','strings',...['a','ä','猫','🐈'].map(c=>c.repeat(1000)))
exports.edge=()=>{
    const x={key:1}
    x.self=x
    return rutis.call('sink','edge',x).back===x
}
"""
SINK_JS = GC_JS + """
const semver=require('semver')
let held,text
exports.change=(obj,data)=>{
    if(data.length>4) {
        if(data[0]+data[1]+data[2]+data[3]!==6) throw Error('wrong page')
        data[3]=99
        if(data[3]!==99) throw Error('stale page')
    }
    obj.changed=semver.major('7.0.0')
    data.push(obj.changed)
    return obj
}
exports.numeric=x=>Array.isArray(x) && x.length===32 && x[0]===-2147483648 && x[31]===2147483647
exports.mixed=x=>Object.is(x[0],-0) && x[1]===1.125 && x[2]===1n<<63n && x[3]===true
exports.medium=(small,dense)=>{
    small.n++;dense[0]++
    return dense.reduce((a,b)=>a+b)
}
exports.pick=raw=>raw[4]
exports.walk=raw=>{
    const iter=raw[Symbol.iterator]()
    for(let j=0;j<4;j++) if(iter.next().value!==j) throw Error('page mismatch')
    raw[4]=123
    return iter.next().value
}
exports.keep=(x,leaf,arr)=>{
    if (x.self!==x || x.left!==x.right || x.left!==leaf || arr!==x.items ||
        !Array.isArray(arr) || arr[0]!==leaf || !Object.keys(leaf).includes("count"))
        throw Error('alias lost')
    held=x
    leaf.count++
    arr.push(x)
    if(arr.pop()!==x || arr.unshift(x)!==3 || arr.shift()!==x) throw Error("array identity lost")
    arr.push(x)
    x.new={link:x}
    delete x.remove
    text=x.text
    return x
}
exports.check=()=>{
    collect()
    if(held.self!==held || held.new.link!==held || held.left!==held.items[0] ||
       text!=='猫'.repeat(40000) || held.text!==text) throw Error('retired alias lost')
    held.left.count++
    return [held.right.count,semver.major(held.left.version),held.later,held.items.length]
}
exports.forget=async()=>{
    held=null;text=null;await new Promise(r=>setImmediate(r));collect();return true
}
exports.strings=(...values)=>{
    if(!values.every((s,i)=>typeof s==='string' && s===['a','ä','猫','🐈'][i].repeat(1000)))
        throw Error('invalid string')
    return rutis.viewStats()
}
exports.edge=x=>{held=x;return {back:x}}
"""
SINK_PY = """
import gc, rutis, humanize
held=None
def change(obj,data):
    if len(data)>4:
        assert sum(data[:4])==6
        data[3]=99
        assert data[3]==99
    obj['changed']=int(humanize.intcomma(7))
    data.append(obj['changed'])
    return obj
def first(obj): return obj['n']
def record(obj):
    import math
    assert obj['__proto__']=='data' and obj['1']=='one' and obj['ok'] is True
    assert 'hidden' not in obj and obj['n'] is None and math.copysign(1,obj['z'])==-1
    obj['ok']=False
    assert obj['ok'] is False
    return obj
def prefix(raw): return raw[0]+raw[1]+raw[2]
def numeric(x):
    return list(x)==[-2**31,2**31-1]*16
def mixed(x):
    import math
    return math.copysign(1,x[0])==-1 and x[1]==1.125 and x[2]==2**63 and x[3] is True
def medium(small,dense):
    assert len(small)==1 and len(dense)==256
    small['n']+=1
    dense[0]+=1
    return sum(dense)
def pick(raw): return raw[4]
def walk(raw):
    it=iter(raw)
    for j in range(4): assert next(it)==j
    raw[4]=123
    return next(it)
def keep(x,leaf,arr):
    global held,text
    assert x['self'] is x and x['left'] is x['right'] is leaf and x['items'] is arr
    assert arr[0] is leaf and 'count' in list(leaf)
    held=x
    leaf['count']+=1
    arr.append(x)
    x['new']={'link':x}
    del x['remove']
    text=x['text']
    return x
def check():
    gc.collect()
    assert held['self'] is held and held['new']['link'] is held and held['left'] is held['items'][0]
    assert text=='猫'*40000 and held['text']==text
    held['left']['count']+=1
    return [held['right']['count'],humanize.intcomma(7000),held['later'],len(held['items'])]
def forget():
    global held,text
    held=text=None
    gc.collect()
    return True
def strings(*values):
    for s,c in zip(values,'aä猫🐈',strict=True):
        assert isinstance(s,str)==(c=='🐈')
        assert s==c*1000 and len(s)==1000 and s[0]==s[-1]==c and s[:3]==c*3 and str(s)==c*1000
    return True
def edge(x):
    global held
    held=x
    return {'back':x}
"""

def project(d,packages,lang,source_code,sink_code,views=True):
    shutil.copytree(packages/'a',d/'a')
    source=d/'a'/('source.py' if lang=='py' else 'source.cjs')
    write(source,source_code)
    write(d/'a'/('sink.cjs' if lang=='py' else 'sink.py'),sink_code)
    doc={'format':1,'runtimes':{},'rows':[]}
    for name,kind in [('sink','js' if lang=='py' else 'py'),('source',lang)]:
        key=kind+'pkg'
        settings={'root':'a','module':name if kind=='py' else './'+name+'.cjs'}
        if name=='source' and views is not None: settings['views']=views
        doc['runtimes'][key]={'modules':{name:settings}}
        doc['rows'].append({'id':name,'name':key+':'+name,'inject':['sink'] if name=='source' else []})
    cfg(d/'rutis.json',doc)
    return source

def exercise(host,packages,lang,rounds,psutil):
    with tempfile.TemporaryDirectory(prefix='rutis views ') as tmp:
        d=Path(tmp)
        py=lang=='py'
        code=SOURCE_PY if py else SOURCE_JS
        source=project(d,packages,lang,code,SINK_JS if py else SINK_PY,views=None)
        with Host(host,d) as h:
            proc=psutil.Process(h.proc.pid)
            def verify(i):
                assert h.call('sink.check')==[i+2,7 if py else '7,000',i+3,3]
            strings=h.call('source.strings')
            print(lang,'strings',strings,flush=True)
            assert strings==([3,0] if py else True)
            assert h.call('source.sizes')
            assert h.call('source.strategies')==sum(range(256))+1
            assert h.call('source.edge') is True
            assert h.call('sink.forget')
            assert h.call('source.send',5)
            assert not h.call('source.dead')
            write(source,'not valid syntax {')
            assert h.op('reload',refresh=['source'],error=True)
            verify(5)
            write(source,code)
            assert h.call('sink.forget')
            until=time.monotonic()+4
            while not h.call('source.dead'):
                assert time.monotonic()<until,('unreachable graph still pinned',h.diag[-8:])
                time.sleep(.02)
            def resources():
                t=proc.cpu_times()
                return dict(cpu_ms=1000*(t.user+t.system),
                            peak_mib=round(proc.memory_info().peak_wset/2**20,3),**sample(proc))
            before=resources()
            samples=[]
            for i in range(rounds):
                assert h.call('source.send',i)
                start=time.perf_counter()
                h.op('reload',refresh=['source'])
                verify(i)
                samples.append(dict(ms=round((time.perf_counter()-start)*1000,3),**resources()))
            assert h.call('sink.forget')
            for _ in range(5):
                assert h.call('source.send',1)
                h.op('reload',refresh=['source','sink'])
            until=time.monotonic()+5
            while proc.num_threads()>before['threads'] and time.monotonic()<until:
                time.sleep(.05)
            after=resources()
            result=dict(lang=lang,before=before,samples=samples,after=after,strings=strings)
            print(lang,'start',before,'last',samples[-1],'after',after,flush=True)
            assert max(v['threads'] for v in samples)<=before['threads']+5,result
            assert after['threads']<=before['threads']+1,result
            return result

if __name__=='__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('host',type=Path)
    parser.add_argument('packages',type=Path)
    parser.add_argument('--rounds',type=int,default=10)
    parser.add_argument('--output',type=Path)
    parser.add_argument('--only',choices=['py','js'])
    a=parser.parse_args()
    packages=a.packages.resolve()
    sys.path.insert(0,str(packages/'tools'))
    import psutil
    data=[]
    for lang in ([a.only] if a.only else ['py','js']):
        data.append(exercise(a.host.resolve(),packages,lang,a.rounds,psutil))
        if a.output: cfg(a.output,data)
