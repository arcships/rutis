"""Same four services, inputs, result vectors and host for all batch sizes."""
from pathlib import Path
from statistics import median
import sys
import tempfile
from embedded import Host, cfg, elapsed, project, write

PY = '''
import time
def vector(count, size):
    rows=[[str(i%10)+".2.1"] for i in range(count)]
    start=time.perf_counter_ns()
    if size==1:
        out=[rutis.call("versions","major",*row) for row in rows]
    else:
        out=[]
        for i in range(0,count,size):
            out.extend(rutis.call_many("versions","major",rows[i:i+size]))
    return [out,(time.perf_counter_ns()-start)/1e6]
'''
JS = '''
exports.vector=(count,size)=>{
    const rows=Array.from({length:count},(_,i)=>[3000+i])
    const start=process.hrtime.bigint()
    let out=[]
    if(size===1) out=rows.map(row=>rutis.call("words","intcomma",...row))
    else for(let i=0;i<count;i+=size)
        out.push(...rutis.callMany("words","intcomma",rows.slice(i,i+size)))
    return [out,Number(process.hrtime.bigint()-start)/1e6]
}
'''

def compare(exe, packages, output):
    sys.path.insert(0,str(packages/'tools'))
    import psutil
    samples=[]
    count=500
    expected={'py':[i%10 for i in range(count)],'js':[format(3000+i,',') for i in range(count)]}
    sizes=[1,8,64,500]
    for run in range(5):
        with tempfile.TemporaryDirectory(prefix='rutis vectors ') as folder:
            d=Path(folder)
            doc=project(d,packages)
            for lang,key,script,file in [('py','words',PY,'pyflow.py'),('js','versions',JS,'jsflow.cjs')]:
                doc['runtimes'][lang+'pkg']['modules'][key]['batch']=True
                path=d/'a'/file
                write(path,path.read_text(encoding='utf8')+script)
            cfg(d/'rutis.json',doc)
            with Host(exe,d) as h:
                proc=psutil.Process(h.proc.pid)
                assert not proc.children(recursive=True)
                def cpu_ms():
                    t=proc.cpu_times()
                    return (t.user+t.system)*1000
                for lang in expected:
                    for size in sizes:
                        assert h.call(lang+'flow.vector',count,size)[0]==expected[lang]
                for rnd in range(5):
                    for size in sizes[::(-1 if (run+rnd)%2 else 1)]:
                        for lang in expected:
                            before=cpu_ms()
                            (value,inner),ms=elapsed(lambda:h.call(lang+'flow.vector',count,size))
                            used=cpu_ms()-before
                            mem=proc.memory_info()
                            assert value==expected[lang]
                            samples.append(dict(run=run,round=rnd,lang=lang,size=size,
                                ms=round(ms,4),inner_ms=round(inner,4),cpu_ms=round(used,3),
                                rss_mib=round(mem.rss/2**20,2),private_mib=round(mem.private/2**20,2)))
            cfg(output,dict(count=count,samples=samples))
    for lang in expected:
        for size in sizes:
            group=[s for s in samples if s['lang']==lang and s['size']==size]
            print(lang,size,'median',median(s['ms'] for s in group),
                  'inner',median(s['inner_ms'] for s in group),
                  'cpu total',round(sum(s['cpu_ms'] for s in group),2))

if __name__=='__main__':
    compare(*(Path(arg).resolve() for arg in sys.argv[1:]))
