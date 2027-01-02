"""Real packages, ordinary allocations, GC pressure and independently reloaded participants."""
import argparse
import json
from pathlib import Path
import shutil
import sys
import tempfile
import time
import zlib
from embedded_packages import Host, cfg, write

PY_SOURCE = '''
import gc, rutis
def send(i):
    global data
    data=bytearray(65540)
    data[3]=i
    view=memoryview(data)[3:-1]
    answer=rutis.call("sink","keep",view)
    view.release()
    answer[1]=99
    gc.collect()
    return [data[3],data[5]]
def resize():
    try: data.append(1)
    except BufferError: return False
    return True
def bounced():
    global back
    back=rutis.call("sink","keep",bytearray(65536))
    return len(back)
'''
JS_SOURCE = '''
const v8=require('v8')
v8.setFlagsFromString('--expose_gc')
const collect=require('vm').runInNewContext('gc')
exports.send=i=>{
    const data=Buffer.alloc(65540)
    data[3]=i
    const answer=rutis.call("sink","keep",data.subarray(3,-1))
    answer[1]=99
    const values=[data[3],data[5]]
    data.buffer.transfer()
    if(data.length!==0) throw Error("detach failed")
    collect()
    return values
}
let back
exports.bounced=()=>{
    back=rutis.call("sink","keep",Buffer.alloc(65536))
    return back.length
}
'''
PY_SINK = '''
import gc, crc32c
held=None
def keep(data):
    global held
    assert isinstance(data,memoryview)
    held=data
    data[0]+=1
    return data[1:]
def inspectHeld():
    gc.collect()
    return [held[0],held[2],len(held),crc32c.crc32c(held)]
def forget():
    global held
    held=None
    gc.collect()
    return True
'''
JS_SINK = '''
const {crc32}=require("@node-rs/crc32")
require('v8').setFlagsFromString('--expose_gc')
const collect=require('vm').runInNewContext('gc')
let held
exports.keep=data=>{
    if(!Buffer.isBuffer(data)) throw Error('invalid view')
    held=data
    data[0]++
    return data.subarray(1)
}
exports.inspectHeld=()=>[held[0],held[2],held.length,crc32(held)]
exports.forget=async()=>{held=null;collect();return true}
'''

def sample(p):
    m=p.memory_info()
    return dict(threads=p.num_threads(),rss_mib=round(m.rss/2**20,3),
                private_mib=round(m.private/2**20,3))

def exercise(host,packages,lang,rounds,checksum,psutil):
    with tempfile.TemporaryDirectory(prefix='rutis native ') as tmp:
        d=Path(tmp)
        shutil.copytree(packages/'a',d/'a')
        py=lang=='py'
        source=d/'a'/('source.py' if py else 'source.cjs')
        code=PY_SOURCE if py else JS_SOURCE
        write(source,code)
        write(d/'a'/('sink.cjs' if py else 'sink.py'),JS_SINK if py else PY_SINK)
        doc={'format':1,'runtimes':{},'rows':[]}
        for name,kind in [('sink','js' if py else 'py'),('source',lang)]:
            key=kind+'pkg'
            doc['runtimes'][key]={'modules':{name:{'root':'a','module':name if kind=='py' else './'+name+'.cjs'}}}
            doc['rows'].append({'id':name,'name':key+':'+name,'inject':['sink'] if name=='source' else []})
        cfg(d/'rutis.json',doc)
        with Host(host,d) as h:
            p=psutil.Process(h.proc.pid)
            def verify(i):
                data=bytearray(65536)
                data[0]=i+1
                data[2]=99
                assert h.call('sink.inspectHeld')==[i+1,99,len(data),checksum(data)]
            assert h.call('source.send',0)==[1,99]
            verify(0)
            if py:
                assert h.call('source.resize') is False
            write(source,'not valid syntax {')
            assert h.op('reload',refresh=['source'],error=True)
            verify(0)
            write(source,code)
            assert h.call('sink.forget')
            if py:
                until=time.monotonic()+4
                while not h.call('source.resize'):
                    assert time.monotonic()<until,'bytearray stayed pinned after V8 GC'
                    time.sleep(.01)
            before=sample(p)
            samples=[]
            # Replace the only live view each round. The tests never request
            # manual release during reload. The previous source must retire.
            for i in range(rounds):
                seq=i%240
                assert h.call('source.send',seq)==[seq+1,99]
                start=time.perf_counter()
                h.op('reload',refresh=['source'])
                verify(seq)
                samples.append(dict(ms=round((time.perf_counter()-start)*1000,3),**sample(p)))
            assert h.call('sink.forget')
            for _ in range(5):
                assert h.call('source.bounced')==65535
                h.op('reload',refresh=['source','sink'])
            until=time.monotonic()+4
            while p.num_threads()>before['threads']+2 and time.monotonic()<until:
                time.sleep(.05)
            after=sample(p)
            result=dict(lang=lang,before=before,samples=samples,after=after)
            print(lang,'start',before,'last',samples[-1],'after',after,flush=True)
            assert max(v['threads'] for v in samples)<=before['threads']+7,result
            assert after['threads']<=before['threads']+2,result
            return result

if __name__=='__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('host',type=Path)
    parser.add_argument('packages',type=Path)
    parser.add_argument('--rounds',type=int,default=12)
    parser.add_argument('--output',type=Path)
    a=parser.parse_args()
    packages=a.packages.resolve()
    sys.path[:0]=[str(packages/'tools'),str(packages/'a')]
    import psutil, crc32c
    result=[]
    for lang,check in [('py',zlib.crc32),('js',crc32c.crc32c)]:
        result.append(exercise(a.host.resolve(),packages,lang,a.rounds,check,psutil))
        if a.output:
            cfg(a.output,result)
