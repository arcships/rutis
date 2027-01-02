"""Compare equivalent Python -> Node and Node -> Python services on Windows x64.
The existing process runtimes need an SDK entry. Generate one per module, not
one binding per function. No code is written into installed packages.
"""
import argparse
import json
import os
import shutil
from pathlib import Path
from statistics import median
import sys
import tempfile
import time

ROOT=Path(__file__).resolve().parents[2]
sys.path.insert(0,str(ROOT/'cpp/tests'))
from embedded_packages import Host, project, write, cfg, PY_FLOW, JS_FLOW

def external(d, packages):
    project(d, packages)
    anchor=d/'a'
    cfg(anchor/'package.json',{'type':'commonjs','private':True})
    # Make Python modules visible to the existing py: runner in its project.
    for name,inject,module,source in [('words',[], 'humanize',''),
                                       ('pyflow',['versions'], '',PY_FLOW)]:
        prelude='''from rutis import define_plugin
import inspect, types
'''
        source=source or f'import {module} as _package\n'
        post='''
_defs = {key:fn for key,fn in MODULE.items() if not key.startswith('_') and inspect.isroutine(fn)}
def _apply(ctx,config):
    global rutis
    proxies = {name:ctx.use(name) for name in INJECT}
    rutis = types.SimpleNamespace(call=lambda svc,method,*args:getattr(proxies[svc],method)(*args))
    ctx.provide(SERVICE,types.SimpleNamespace(**_defs))
plugin=define_plugin(_apply,inject=INJECT,provides={SERVICE:{k:"async" if inspect.iscoroutinefunction(v) else "sync" for k,v in _defs.items()}})
'''.replace('MODULE','vars(_package)' if module else 'globals()').replace('INJECT',repr(inject)).replace('SERVICE',repr(name))
        write(anchor/(name+'.py'),prelude+source+post)
    sdk=(ROOT/'node/rutis/src/index.mjs').as_uri()
    for name,inject,module,source in [('versions',[],'semver',''),
                                       ('jsflow',['words'],'',JS_FLOW)]:
        prelude=f'''import {{definePlugin}} from "{sdk}"
import {{createRequire}} from 'node:module'
const require=createRequire(import.meta.url)
let rutis
const exports={'require("semver")' if module else '{}'}
'''
        post='''
const api=Object.fromEntries(Object.entries(exports).filter(([k,v])=>!k.startsWith('_')&&typeof v==="function"))
const shape=Object.fromEntries(Object.keys(api).map(k=>[k,k==="later"?"async":"sync"]))
export default definePlugin({inject: INJECT, provides:{SERVICE:shape},apply(ctx){
    const proxies=Object.fromEntries(INJECT.map(n=>[n,ctx.use(n)]))
    rutis={call:(n,method,...args)=>proxies[n][method](...args)}
    ctx.provide(SERVICE,api)
}})
'''.replace('INJECT',json.dumps(inject)).replace('SERVICE',json.dumps(name))
        write(anchor/(name+'.mjs'),prelude+source+post)
    cfg(d/'rutis.json',{'format':1,
        'runtimes':{'py':{'python':sys.executable,'project':'a'},
                    'node':{'runtime':str(ROOT/'node/rutis-runtime'),'project':'a'}},
        'rows':[{'id':n,'name':('py:'+n if n in ('words','pyflow') else './a/'+n+'.mjs')}
                for n in ['words','versions','pyflow','jsflow']]})

def compatibility(exe, packages):
    with tempfile.TemporaryDirectory(prefix='rutis compat ') as folder:
        d=Path(folder)
        external(d,packages)
        shutil.copytree(packages/'b',d/'b')
        # Ask the same SDK worker to import from b *after* a has been used.
        with (d/'a/pyflow.py').open('a',encoding='utf8') as f:
            f.write('''
def test_second():
    import importlib
    sys.path.insert(0,SECOND)
    try:
        return importlib.import_module("humanize").__version__
    finally:
        sys.path.pop(0)
_defs["test_second"]=test_second
plugin=define_plugin(_apply,inject=["versions"],provides={"pyflow":{k:"async" if inspect.iscoroutinefunction(v) else "sync" for k,v in _defs.items()}})
'''.replace('SECOND',repr(str(d/'b'))))
        path=d/'a/jsflow.mjs'
        code=path.read_text(encoding='utf8')
        path.write_text(code.replace('const api=',"""exports.test_second=()=>createRequire(SECOND)('semver/package.json').version
const api=""".replace('SECOND',json.dumps(str(d/'b/entry.cjs')))),encoding='utf8')
        with Host(exe,d) as h:
            assert h.call('jsflow.ws')==1
            assert h.call('jsflow.crc')==0xcbf43926
            assert h.call('pyflow.image')==[5,6,7]
            assert h.call('pyflow.later')==7 and h.call('jsflow.later')==8
            results={lang:[h.call(lang+'flow.info')[2],h.call(lang+'flow.test_second')] for lang in ('py','js')}
            print('process compatibility',results,flush=True)
            return results

def resource(proc):
    procs=[proc]+proc.children(recursive=True)
    rss=private=cpu=0
    for p in procs:
        m=p.memory_info()
        rss+=m.rss
        private+=getattr(m,'private',m.rss)
        t=p.cpu_times()
        cpu+=t.user+t.system
    return {'processes':len(procs),'rss_mib':round(rss/2**20,2),
            'private_mib':round(private/2**20,2),'cpu_ms':round(cpu*1000,2)}

def elapsed(fn):
    start=time.perf_counter_ns()
    result=fn()
    return result,(time.perf_counter_ns()-start)/1e6

def run(exe,d,embedded,count,rounds,psutil):
    out={}
    with Host(exe,d) as h:
        out['start_ms']=round(h.start_ms,3)
        assert all(row['state']=='running' for row in h.first['rows'].values()),(h.first,h.diag)
        proc=psutil.Process(h.proc.pid)
        out['ready']=resource(proc)
        print('ready',out,flush=True)
        for lang in ('py','js'):
            info=h.call(lang+'flow.info')
            out[lang]=info
            assert (info[0]==h.proc.pid)==embedded
            assert h.call(lang+'flow.compute',1)=='3,000'
        assert h.call('versions.major','3.2.1')==3
        assert h.call('words.intcomma',3000)=='3,000'
        assert out['js'][1]=='v26.15.0',out['js']
        for lang in ('py','js'):
            assert h.call(lang+'flow.compute',20)==('60,000' if lang=='py' else '3,000')
        out['warm']=resource(proc)
        for lang in ('py','js'):
            target=lang+'flow.compute'
            # One outer request, count synchronous calls across the language boundary.
            samples=[]
            before=resource(proc)['cpu_ms']
            for _ in range(rounds):
                value,ms=elapsed(lambda:h.call(target,count))
                assert value==(format(3000*count,',') if lang=='py' else '3,000'),value
                samples.append(round(ms,3))
            out[lang+'_batch_ms']=samples
            out[lang+'_cpu_ms']=round(resource(proc)['cpu_ms']-before,2)
            print(lang,'batch',samples,flush=True)
        out['after_calls']=resource(proc)
        # Same source edit, explicit reload, then the first verified cross-call.
        for lang in ('py','js'):
            suffix='.py' if lang=='py' else ('.cjs' if embedded else '.mjs')
            key=lang+'flow'
            path=d/'a'/(key+suffix)
            original=path.read_text(encoding='utf8')
            token='REVISION = 0' if lang=='py' else 'REVISION=0'
            assert token in original
            def update(i):
                write(path,original.replace(token,token[:-1]+str(i)))
                h.op('reload',refresh=[key])
                assert h.call(key+'.compute',1)==format(3000+i,',')
            times=[round(elapsed(lambda:update(i))[1],3) for i in range(1,rounds+1)]
            out[lang+'_reload_ms']=times
            print(lang,'edit',times,flush=True)
        time.sleep(.25)
        out['after_reload']=resource(proc)
    return out

def main():
    p=argparse.ArgumentParser()
    p.add_argument('embedded',type=Path)
    p.add_argument('process',type=Path)
    p.add_argument('packages',type=Path)
    p.add_argument('output',type=Path)
    p.add_argument('--runs',type=int,default=5)
    p.add_argument('--rounds',type=int,default=5)
    p.add_argument('--count',type=int,default=500)
    args=p.parse_args()
    sys.path.insert(0,str(args.packages.resolve()/'tools'))
    import psutil
    control=args.packages.resolve()/'control/node_modules/node-win-x64/bin'
    os.environ['PATH']=str(control)+os.pathsep+os.environ['PATH']
    output={'count':args.count,'runs':args.runs,'rounds':args.rounds,'embedded':[],'process':[]}
    output['compatibility']=compatibility(args.process.resolve(),args.packages.resolve())
    for i in range(args.runs):
        for key in (['process','embedded'] if i%2==0 else ['embedded','process']):
            with tempfile.TemporaryDirectory(prefix='rutis comparison ') as folder:
                d=Path(folder)
                print(key,i,flush=True)
                (project if key=='embedded' else external)(d,args.packages.resolve())
                result=run(getattr(args,key).resolve(),d,key=='embedded',args.count,args.rounds,psutil)
                output[key].append(result)
                cfg(args.output,output)
    for key in ['process','embedded']:
        runs=output[key]
        print(key,'startup',median(x['start_ms'] for x in runs))
        for phase in ('ready','warm','after_calls','after_reload'):
            print(phase,{k:round(median(x[phase][k] for x in runs),3) for k in runs[0][phase]})
        for lang in ('py','js'):
            for what in ('batch','reload'):
                print(lang,what,median(t for run in runs for t in run[lang+'_'+what+'_ms']))
            print(lang,'cpu',median(x[lang+'_cpu_ms'] for x in runs))

if __name__=='__main__':
    main()
