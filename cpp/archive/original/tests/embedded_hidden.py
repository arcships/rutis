"""A dependency retains a cycle only via JS edges invisible to property scans."""
import argparse
import shutil
from pathlib import Path
import tempfile
import time
from embedded_multi import project, RING_JS, RING_PY, DRIVER, Host, write

BOX = """
class Vault {
    #value
    put(x){this.#value=x}
    get(){return this.#value}
}
const vault=new Vault()
let native
let key={}, table=new WeakMap(), saved
exports.put=(mode,x)=>{
    if(mode==='native'){ native=require('./pin.node'); native(x) }
    if(mode==='private') vault.put(x)
    if(mode==='weakmap') table.set(key,x)
    if(mode==='closure') saved=()=>x
    if(mode==='promise') saved=Promise.resolve(x)
}
exports.get=()=>native?.() || vault.get() || table.get(key) || (typeof saved==='function'?saved():saved)
exports.clear=()=>{if(native){native(null); native=null};vault.put(null);key={};saved=null;return true}
"""
HIDDEN = RING_JS+"""
const box=require('./box.cjs')
exports.hasInspector=()=>process.features.inspector
exports.hide=mode=>{
    box.put(mode,anchor())
    anchor=null
    return true
}
exports.read=async n=>{
    const original=await box.get()
    let x=original
    for(let j=0;j<n;j++){
        if(x.self!==x || ![7,'7,000'].includes(x.version)) throw Error('lost identity')
        x=x.next
    }
    if(x!==original) throw Error('broken cycle')
    original.next.data.i+=1
    return original.next.data.i
}
exports.release=()=>box.clear()
"""

def run(host, packages, shape):
    with tempfile.TemporaryDirectory(prefix='rutis roots ') as tmp:
        d=Path(tmp)
        names=['r'+str(i) for i in range(len(shape))]
        scripts={key:(('py',RING_PY) if ch=='p' else ('js',RING_JS))
                 for key,ch in zip(names,shape)}
        scripts.update(r0=('js',HIDDEN),driver=('py',DRIVER))
        project(d,packages,scripts,{'driver':names})
        write(d/'a'/'box.cjs',BOX)
        addon=host.with_name('rutis-test-pin.node')
        if addon.exists(): shutil.copyfile(addon,d/'a'/'pin.node')
        with Host(host,d) as h:
            def wait(goal):
                start=time.monotonic()
                while True:
                    time.sleep(.12)
                    alive=[h.call(x+'.alive') for x in names]
                    if alive==[goal]*len(names): break
                    assert min(alive)>=goal and time.monotonic()-start<7,(shape,mode,alive,h.diag[-8:])
            for mode in ('private','weakmap','closure','promise','native'):
                assert h.call('driver.build',names,32)==32
                assert h.call('r0.hide',mode)
                for key in names[1:]: assert h.call(key+'.clear')
                time.sleep(.7)
                assert h.call('r0.read',len(names))==1
                wait(1)
                assert not h.call('r0.hasInspector')
                assert h.call('r0.read',len(names))==2
                assert h.call('r0.release')
                wait(0)
                print(shape,mode,'retained, mutated, released',flush=True)

if __name__=='__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('host',type=Path)
    parser.add_argument('packages',type=Path)
    a=parser.parse_args()
    for shape in ('jpj','jjj'):
        run(a.host.resolve(),a.packages.resolve(),shape)
