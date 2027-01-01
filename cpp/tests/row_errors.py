"""Unhandled row failures and process exits in a shared Node runtime."""
import json
from pathlib import Path
import subprocess
import tempfile
from host import ROOT, HOST, ENV, request, receive
from remote import until

SDK = (ROOT/'node/rutis/src/index.mjs').as_uri()
ACTION = """
import {definePlugin} from 'SDK'
export default definePlugin({
  provides: { fire: { go: 'sync' } },
  apply(ctx) {
    ctx.provide('fire',{go(which) {
      setTimeout(() => {
        if (which === 'exit') process.exit(31)
        if (which === 'reject') return void Promise.reject(new Error('reject-me'))
        throw new Error('throw-me')
      }, 40)
      return 'scheduled'
    }})
  }
})
"""
NEIGHBOR = """
import {definePlugin} from 'SDK'
export default definePlugin({
  provides:{ neighbor:{ read:'sync' } },
  apply(ctx) {ctx.provide('neighbor',{read(){return 17}})}
})
"""

def scenario(w, command, fault):
    for name, script in [('action',ACTION), ('neighbor',NEIGHBOR)]:
        (w/(name+'.mjs')).write_text(script.replace('SDK',SDK))
    (w/'package.json').write_text('{"type":"module"}')
    runtimes={'node':{'runtime':str(ROOT/'node/rutis-runtime'),'restart':'no'}}
    doc={'runtimes':runtimes,'rows':[{'id':name,'name':'./'+name+'.mjs'} for name in ('action','neighbor')]}
    (w/'rutis.json').write_text(json.dumps(doc))
    with (w/'err').open('w') as errors:
        p=subprocess.Popen([HOST,command,'--stdio'],cwd=w,stdin=subprocess.PIPE,stdout=subprocess.PIPE,
                           stderr=errors,text=True,env=ENV)
        try:
            initial=receive(p)['value']
            pid=initial['runtimes']['node']
            assert request(p,'call',target='fire.go',args=[fault])=='scheduled'
            if fault=='exit':
                end=until(p,lambda state:state['runtimes']['node'] is None)
                assert 'fire' not in end['services'] and 'neighbor' not in end['services'],end
            else:
                end=until(p,lambda state:state['rows']['action']['state']=='failed')
                assert 'fire' not in end['services'] and end['runtimes']['node']==pid,end
                assert request(p,'call',target='neighbor.read')==17
                assert (fault+'-me') in end['rows']['action']['error'],end
            request(p,'shutdown')
            assert p.wait(timeout=8)==0
        finally:
            if p.poll() is None:
                p.kill()
                p.wait()
            p.stdin.close()
            p.stdout.close()
    if fault=='exit':
        logs=(w/'err').read_text()
        assert 'row action called process.exit(31)' in logs,logs
    print('PASS',command,fault)

if __name__=='__main__':
    for mode in ('run','dev'):
        for issue in ('throw','reject','exit'):
            with tempfile.TemporaryDirectory(prefix='rutis attribution ') as d:
                scenario(Path(d),mode,issue)
