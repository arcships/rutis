"""Real JS Cordis, Node leaf and Python on one call chain."""
import json
import sys
from pathlib import Path
import tempfile
import time
from host import ROOT, HOST, ENV, request
from remote import PY, running, until

CORDIS = """
export default {
  name: 'owner',
  apply(ctx) {
    ctx.provide('worker', {
      plain() { return 'plain' },
      later() { return new Promise(resolve => setTimeout(()=>resolve('later'), 25)) },
      micro() { return Promise.resolve('micro') },
      fail() { throw new Error('broken method') },
      slow() { return new Promise(resolve => setTimeout(()=>resolve('slow'), 1150)) }
    })
  }
}
"""
BRIDGE = """
from rutis import define_plugin
def apply(ctx, config):
    worker = ctx.use('worker')
    class Relay:
        def run(self, op):
            return getattr(worker, op)()
    ctx.provide('relay', Relay())
plugin = define_plugin(apply,inject=['worker'],provides={'relay': {'run': 'sync'}})
"""
LEAF = """
import {definePlugin} from 'SDK'
export default definePlugin({
  inject: ['relay'],
  provides: { caller: { run: 'sync' } },
  apply(ctx) {
    ctx.provide('caller', {run(op) {
      try {return ctx.use('relay').run(op)}
      catch (e) {return [e.name, e.message]}
    }})
  }
})
"""

def run(w, third=False, api=None):
    (w/'package.json').write_text('{"type":"module"}')
    (w/'action.mjs').write_text(CORDIS)
    (w/'relay.py').write_text(BRIDGE)
    (w/'caller.mjs').write_text(LEAF.replace('SDK',(ROOT/'node/rutis/src/index.mjs').as_uri()))
    rows=[{'name':'./action.mjs','id':'owner'},{'name':'py:relay','id':'relay'},{'name':'./caller.mjs','id':'caller'}]
    runtimes=dict(PY,node={"runtime":str(ROOT/'node/rutis-runtime')})
    if third:
        (w/'bounce.mjs').write_text(LEAF.replace('SDK',(ROOT/'node/rutis/src/index.mjs').as_uri())
            .replace("['relay']","['worker']").replace("caller:","bounce:").replace("'caller'","'bounce'")
            .replace("ctx.use('relay').run(op)","ctx.use('worker')[op]()")
            .replace('return [e.name, e.message]','throw e'))
        (w/'relay.py').write_text(BRIDGE.replace("'worker'","'bounce'").replace("getattr(worker, op)()","worker.run(op)"))
        runtimes['bun']={'runtime':str(ROOT/'bun/rutis-bun')}
        rows.append({'id':'bounce','name':'bun:./bounce.mjs'})
    with running(w,{'rows':rows,'runtimes':runtimes}) as (p,initial):
        assert all(row['state']=='running' for row in initial['rows'].values()), initial
        def call(target,*args):
            return request(p,'call',target=target,args=args)
        assert call('worker.plain') == call('relay.run','plain') == call('caller.run','plain') == 'plain'
        for _ in range(2):
            for op in ('micro','later'):
                name, path = call('caller.run',op)
                assert name=='SyncWaitCycle' and all(k in path for k in ('relay.run','worker.'+op,'node','py')),path
                if third:
                    assert 'bounce.run' in path and 'bun' in path,path
                assert call('caller.run','plain')=='plain'
            failure=call('caller.run','fail')
            assert failure[0]=='Error' and 'broken method' in failure[1],failure
            assert call('worker.later')=='later'
        if not third:
            assert call('relay.run','slow')=='slow'
        summary=request(p,'inspect')['resources']
        for field in ('waits','wire_calls','wire_pending','references'):
            assert not summary[field],summary
    if api:
        import subprocess
        subprocess.run([api,w/'rutis.json'],env=ENV,check=True,timeout=45)
    print('PASS Cordis sync, Promise, timer, exception, zero pending',len(runtimes),'processes')

if __name__=='__main__':
    with tempfile.TemporaryDirectory(prefix="rutis cordis ") as w:
        run(Path(w),'--bun' in sys.argv,sys.argv[sys.argv.index('--api')+1] if '--api' in sys.argv else None)
