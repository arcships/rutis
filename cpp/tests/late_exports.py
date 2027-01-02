"""One SDK process with two live copies publishing the same name after load."""
from pathlib import Path
import json
import os
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
DRIVER = Path(sys.argv[1]).resolve()
JS = """
function apply(ctx, title) {
  let unpublish
  ctx.provide('control', {
    pid() { return process.pid },
    publish() { unpublish = ctx.provide('item', { read() { return title } }) },
    async clear() { await unpublish() },
  })
}
"""
GO = """
package main
import (
    "os"
    "context"
    rutis "github.com/arcships/rutis/go/rutis"
)
type Item struct { title string }
func (i *Item) Read(ctx context.Context) (string, error) { return i.title,nil }
type Control struct { c *rutis.Ctx; title string; release func() }
func (c *Control) Pid(ctx context.Context) (int, error) { return os.Getpid(),nil }
func (c *Control) Publish(ctx context.Context) (bool, error) {
    c.release=c.c.Provide("item",&Item{c.title})
    return true,nil
}
func (c *Control) Clear(ctx context.Context) (bool, error) { c.release(); return true,nil }
func main() {
    rutis.Serve(rutis.Define(rutis.Plugin[string]{
        Name:"late",
        Provides:rutis.Provides{"control":rutis.MethodsOf[*Control]()},
        Apply:func(ctx *rutis.Ctx, title string) error {
            ctx.Provide("control",&Control{c:ctx,title:title})
            return nil
        },
    }))
}
"""


def run(folder, lang):
    if lang=="go":
        binary=folder/("late.exe" if os.name=="nt" else "late")
        sdk="github.com/arcships/rutis/go/rutis"
        (folder/"go.mod").write_text(f'module rutis.local/late\n\ngo 1.24\nrequire {sdk} v0.0.0\n'
                f'replace {sdk} => "{(ROOT/"go/rutis").as_posix()}"\n',encoding="utf8")
        (folder/"main.go").write_text(GO,encoding="utf8")
        subprocess.run(["go","build","-o",binary,"."],env=dict(os.environ,GOWORK="off",GOPROXY="off"),
                       cwd=folder,check=True,timeout=150)
        rt={"go":{"binaries":[str(binary)]}}
        name="go:late"
    else:
        source=JS
        if lang=="cordis":
            source+="export default { name: 'late', apply }\n"
        else:
            source+=f"import {{definePlugin}} from '{(ROOT/'node/rutis/src/index.mjs').as_uri()}'\n"
            source+="export default definePlugin({apply, provides:{control:{pid:'sync', publish:'sync', clear:'async'}}})\n"
        (folder/"late.mjs").write_text(source,encoding="utf8")
        (folder/"package.json").write_text('{"type":"module"}')
        if lang=="bun":
            rt={"bun":{"runtime":str(ROOT/"bun/rutis-bun")}}
            name="bun:./late.mjs"
        else:
            rt={"node":{"runtime":str(ROOT/"node/rutis-runtime")}}
            name="./late.mjs"
    row={"id":"publisher","name":name,"config":{"__jsExpr":"with.title"}}
    doc={"runtimes":rt,"rows":[{"id":"group","group":True,"instanced":True,"config":[row]}]}
    config=folder/"rutis.json"
    config.write_text(json.dumps(doc),encoding="utf8")
    subprocess.run([DRIVER,config],check=True,timeout=50)
    print("PASS late exports",lang,flush=True)


if __name__=="__main__":
    for mode in sys.argv[2:]:
        with tempfile.TemporaryDirectory(prefix="rutis shared ") as folder:
            run(Path(folder).resolve(),mode)
