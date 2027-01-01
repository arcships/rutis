"""How much does a separate interpreter per row cost at equal dependency versions?"""
import json
import os
from pathlib import Path
from statistics import median
import sys
import tempfile
from embedded import Host, cfg, external, project, resource, write

def sample(exe, packages, pairs, embedded, psutil, shared=False):
    with tempfile.TemporaryDirectory(prefix='rutis scale ') as folder:
        d=Path(folder)
        (project if embedded else external)(d,packages)
        doc=json.loads((d/'rutis.json').read_text(encoding='utf8'))
        rows=[]
        for i in range(pairs):
            for key,lang,ext,entry in [('words','pypkg','.py','humanize'),('versions','jspkg','.mjs','semver')]:
                service=key+str(i)
                if embedded:
                    config={'root':'a','module':entry}
                    if shared:
                        config['share']='stateless'
                    doc['runtimes'][lang]['modules'][service]=config
                    name=lang+':'+service
                else:
                    code=(d/'a'/(key+ext)).read_text(encoding='utf8')
                    write(d/'a'/(service+ext),code.replace(key,service))
                    name='py:'+service if lang=='pypkg' else './a/'+service+ext
                rows.append({'id':service,'name':name})
        doc['rows']=rows
        cfg(d/'rutis.json',doc)
        with Host(exe,d) as host:
            assert len(host.first['rows'])==2*pairs
            for i in range(pairs):
                assert host.call('words'+str(i)+'.intcomma',3000)=='3,000'
                assert host.call('versions'+str(i)+'.major','3.2.1')==3
            process=psutil.Process(host.proc.pid)
            threads=sum(p.num_threads() for p in [process]+process.children(recursive=True))
            return dict(rows=pairs*2,start_ms=round(host.start_ms,2),threads=threads,**resource(process))

if __name__=='__main__':
    emb,proc,packages,out=[Path(a).resolve() for a in sys.argv[1:]]
    sys.path.insert(0,str(packages/'tools'))
    import psutil
    os.environ['PATH']=str(packages/'control/node_modules/node-win-x64/bin')+os.pathsep+os.environ['PATH']
    results=[]
    for pairs in (1,4,8,12):
        for embedded,shared in [(False,False),(True,False),(True,True)]:
            samples=[sample(emb if embedded else proc,packages,pairs,embedded,psutil,shared) for _ in range(3)]
            summary={k:median(s[k] for s in samples) for k in samples[0]}
            print('shared' if shared else 'isolated' if embedded else 'process',summary,flush=True)
            results.append(dict(embedded=embedded,shared=shared,median=summary,samples=samples))
            cfg(out,results)
