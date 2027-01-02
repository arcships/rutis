"""Exercise the actual module ABI, including nested owner-thread event delivery."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

plugins = {
    "probe": '''
    if (ctx.defining()) ctx.require("math");
    if (ctx.handle("probe","values")) {
        auto input=ctx.arg(0);
        auto obj=ctx.object();
        ctx.put(obj,"api",ctx.integer(ctx.api()));
        ctx.put(obj,"flag",ctx.boolean(!ctx.truth(ctx.get(input,"flag"))));
        ctx.put(obj,"ratio",ctx.real(ctx.decimal(ctx.get(input,"ratio"))+0.5));
        ctx.put(obj,"missing",ctx.get_or(input,"x",ctx.null()));
        ctx.put(obj,"key",ctx.string(ctx.key(input,0)));
        ctx.put(obj,"kind",ctx.string(ctx.type(input)));
        ctx.put(obj,"method",ctx.boolean(ctx.contains(ctx.methods("math"),"answer")));
        ctx.put(obj,"args",ctx.args(ctx.arg_or(1,ctx.integer(5)),ctx.string("end")));
        ctx.reply(obj);
    }
    if (ctx.handle("probe","pipeline"))
        ctx.reply(ctx.waterfall("adjust",ctx.args(ctx.integer(40))));
    if (ctx.handle("probe","bail"))
        ctx.reply(ctx.bail("select",ctx.list()));
    if (ctx.handle("probe","bad")) {
        ctx.save(ctx.integer(1));
        ctx.arg(2);
        if (ctx.failed()) return;
        ctx.fail("should have failed");
    }
    if (ctx.handle("probe","state")) ctx.reply(ctx.state());
''',
    "first": '''
    if (ctx.listen("adjust"))
        ctx.reply(ctx.integer(ctx.number(ctx.next())+1));
    if (ctx.listen("select")) ctx.reply(ctx.boolean(false));
    if (ctx.handle("math","answer")) ctx.reply(ctx.integer(42));
''',
    "second": '''
    if (ctx.defining()) ctx.require("math");
    if (ctx.listen("adjust"))
        ctx.reply(ctx.integer(ctx.number(ctx.arg(0))+1));
    if (ctx.listen("select")) ctx.reply(ctx.integer(0));
'''
}
with tempfile.TemporaryDirectory(prefix="rutis sdk ") as tmp:
    root=Path(tmp)
    cfg={"rows":[{"id":name,"name":"cpp:"+name} for name in plugins]}
    (root/"rutis.json").write_text(json.dumps(cfg))
    for name,body in plugins.items():
        (root/(name+".cpp")).write_text('#include <rutis/module.hpp>\nvoid plugin(rutis::Module& ctx) {\n'+body+'}\n')
    calls=[{"op":"call","target":"probe."+name,"args":[{"flag":False,"ratio":1.25}]}
           for name in ("values","pipeline","bail","bad","state")]
    cmds="\n".join(map(json.dumps,calls+[{"op":"shutdown"}]))+"\n"
    # Queue the calls only after the native providers and listeners are live.
    result=subprocess.run([Path(sys.argv[1]).resolve(),"run","--stdio","--wait-ready"],cwd=root,input=cmds,
                          stdout=subprocess.PIPE,text=True,timeout=45)
    records=[json.loads(s[7:]) for s in result.stdout.splitlines() if s.startswith("rutis> ")]
    print(records[1:-1],flush=True)
    assert result.returncode==0 and len(records)==7, result
    assert records[1]["value"]=={"api":1,"flag":True,"ratio":1.75,"missing":None,
                                 "key":"flag","kind":"object","method":True,"args":[5,"end"]}
    assert records[2]["value"]==42 and records[3]["value"]==0
    assert not records[4]["ok"] and "missing argument 2" in records[4]["error"]
    assert records[5]["value"] is None
    print("PASS SDK types, method discovery, waterfall, bail, failed write isolation")
