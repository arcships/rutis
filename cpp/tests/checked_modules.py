"""Direct worker conformance and live module transactions, run by source-modules."""
from pathlib import Path
import json
import subprocess
import tempfile

PRELUDE = """
using V = rutis::Module::Value;
struct PairZ { V a,b; };
V ztestConsume(PairZ& p){return std::move(p.a);}
V ztestForward(PairZ& q){return ztestConsume(q);}
V& ztestBorrow(PairZ& p){return p.b;}
"""
BAD = {
    "void x(PairZ& p,rutis::Module& ctx){ztestForward(p);ctx.reply(p.a);}": "use of moved field",
    "void x(PairZ& p,rutis::Module& ctx){auto& a=p.a;ztestForward(p);ctx.reply(a);}": "use of moved field",
    "void x(PairZ& p,rutis::Module& ctx){if(ctx.starting())ztestForward(p);ctx.reply(p.a);}": "use of moved field",
    "void x(PairZ& p,int n){while(n--)ztestForward(p);}": "use of moved field",
    "V& x(){PairZ p{};return ztestBorrow(p);}": "borrowed result escapes",
    "int* f(int* x){return x;} int* x(){int a;return f(&a);}": "borrowed result escapes",
    "void publish(int*& out){int a;out=&a;}": "borrowed storage would outlive its owner",
    "void publish(int** out){int a;*out=&a;}": "borrowed storage would outlive its owner",
    "struct Bag{int* link;};void give(Bag& out,int& x){out.link=&x;} void publish(Bag& out){int a;give(out,a);}":
        "borrowed storage would outlive its owner",
    "struct Bag{int* link;};Bag x(){int a=1;Bag b{&a};return b;}": "borrowed storage would outlive its owner",
    "struct Bag{int* link;};Bag x(){int a=1;return Bag{&a};}": "borrowed storage would outlive its owner",
    "void y(PairZ p){} void x(PairZ& p){ztestForward(p);y(p);}": "use of moved field",
    "struct W{V c;PairZ z;}; void x(W& w,rutis::Module& ctx){ztestForward(w.z);ctx.reply(w.z.a);}":
        "use of moved field",
    "V& moved(PairZ& p){return p.a;} void x(PairZ& p,rutis::Module& ctx){auto& v=moved(p);ztestForward(p);ctx.reply(v);}":
        "use of moved field",
    'V x(rutis::Module& ctx){return ctx.get(ctx.integer(1),"k");}': "incompatible value kind",
    'V a(rutis::Module& ctx){return ctx.string("bad");} void x(rutis::Module& ctx){ctx.number(a(ctx));}':
        "incompatible value kind",
}

def compiler(worker):
    cpp=Path(__file__).resolve().parents[1]
    sdk=(cpp/"include/rutis/module.hpp").read_text(encoding="utf8")
    apply=(cpp/"src/portable_module.inc").read_text(encoding="utf8").split('R"cpp(')[1].split(')cpp"')[0]
    source="""int same(){return 41;}
int change(){return 1;}
void plugin(rutis::Module& ctx){ctx.reply(ctx.integer(same()+change()));}
"""
    with tempfile.TemporaryDirectory() as folder:
        tmp=Path(folder)
        def build(code,previous=b"",error=None):
            (tmp/"unit.cpp").write_text("#define RUTIS_IMAGE\n"+sdk+"\n"+code+apply,encoding="utf8")
            (tmp/"module.bin.prev").write_bytes(previous)
            for name in ("module.bin","module.bin.cache","module.bin.stats"):
                (tmp/name).unlink(missing_ok=True)
            p=subprocess.run([worker,"-std=c++23","-j1","-O0","--cache=off","--rutis-incremental",
                              "unit.cpp","-o","module.bin"],cwd=tmp,capture_output=True,timeout=30)
            diag=p.stderr.decode("utf8","replace")
            if error:
                assert p.returncode and "rutis: "+error in diag and not (tmp/"module.bin").exists(),diag
                return
            assert not p.returncode,diag
            stats=tuple(map(int,(tmp/"module.bin.stats").read_text().split()))
            return (tmp/"module.bin").read_bytes(), (tmp/"module.bin.cache").read_bytes(), stats

        initial,cache,first=build(source)
        changed=source.replace("return 1;","return 12;")
        warm,new,second=build(changed,cache)
        cold,_,third=build(changed)
        assert first[0]==third[0]==0 and second[0]>=1 and second[1]<third[1],(first,second,third)
        assert warm==cold and warm!=initial
        assert build(changed,cache[:-1])[0]==cold
        assert build(changed,b"stale ABI"+cache)[2][0]==0
        assert build(source,new)[0]==initial
        print("PASS incremental = clean native image, (reused, generated)", first,second,third,flush=True)
        build(source+PRELUDE+"""
struct Bag {int* link;};
Bag make(int& x){Bag b{};b.link=&x;return b;}
void give(Bag& out,int& x){out.link=&x;}
int good(){int a=3;Bag b{};give(b,a);return *b.link;}
void x(PairZ& p,rutis::Module& ctx){
    ztestForward(p);ctx.reply(p.b);p.a=ctx.integer(2);ctx.reply(p.a);ctx.decimal(p.a);
}
""")
        for case,reason in BAD.items():
            build(source+PRELUDE+case,cache,reason)
        print("PASS field ownership, alias, branch, loop, borrow escape and SDK typing",flush=True)


GRAPH = """#include <rutis/module.hpp>
int unchanged(){return 40;}
int extra(){return 2;}
void plugin(rutis::Module& ctx){
    if(ctx.defining()){
        ctx.version(1);
        ctx.provide("heap","read");
        ctx.provide("heap","damage");
        ctx.provide("heap","integer");
        ctx.graph_field("Node","count","integer");
        ctx.graph_field("Node","next","ref:Node");
        ctx.graph_field("Node","alias","ref:Node");
        return;
    }
    if(ctx.starting() && !ctx.previous_version()){
        auto g=ctx.graph("a");
        auto a=ctx.object();
        auto b=ctx.object();
        ctx.put(a,"count",ctx.integer(7));
        ctx.put(b,"count",ctx.integer(unchanged()));
        ctx.put(a,"next",ctx.link("b"));
        ctx.put(a,"alias",ctx.link("b"));
        ctx.put(b,"next",ctx.link("a"));
        ctx.put(b,"alias",ctx.link("b"));
        ctx.set_node(g,"a","Node",a);
        ctx.set_node(g,"b","Node",b);
        ctx.save(g);
    }
    if(ctx.method("read")){
        auto g=ctx.state();
        auto a=ctx.node(g,"a");
        auto b=ctx.follow(g,ctx.get(a,"next"));
        auto back=ctx.follow(g,ctx.get(b,"next"));
        auto again=ctx.follow(g,ctx.get(back,"alias"));
        auto result=ctx.args(ctx.integer(ctx.number(ctx.get(again,"count"))+extra()),ctx.get(back,"count"));
        ctx.reply(result);
    }
    if(ctx.method("integer")) ctx.reply(ctx.integer(ctx.number(ctx.arg(0))));
    if(ctx.method("damage")){
        auto g=ctx.state();
        auto a=ctx.node(g,"a");
        ctx.put(a,"next",ctx.link("missing"));
        ctx.set_node(g,"a","Node",a);
        ctx.save(g);
    }
}
"""

def graph(root,cfg,edit,call,send,backend):
    file="heap/plugin.cpp"
    (root/"heap").mkdir()
    (root/file).write_text(GRAPH)
    cfg["rows"].append({"id":"heap","name":"cpp:heap"})
    edit("rutis.json",json.dumps(cfg))
    assert call("heap.read")==[42,7]
    v2=GRAPH.replace("version(1)","version(2)").replace("return 2;","return 3;").replace('"count"','"score"')
    v2=v2.replace('"score","integer");','"score","integer",nullptr,"count");\n'
                  '        ctx.graph_field("Node","bonus","integer","9");')
    v2=v2.replace("ctx.reply(result);",'ctx.append(result,ctx.get(b,"bonus"));ctx.reply(result);')
    current=edit(file,v2)
    assert call("heap.read")==[43,7,9]
    assert call("heap.integer",19)==19
    bad=send("heap.integer","not a number")
    assert not bad["ok"] and "expected integer" in bad["error"],bad
    failure=send("heap.damage")
    assert not failure["ok"] and "dangling or mistyped" in failure["error"],failure
    assert call("heap.read")==[43,7,9]
    errors=[
        (v2.replace('ctx.version(2);','ctx.version(2);ctx.graph_field("Node","other","integer");'),"missing or ambiguous"),
        (v2.replace('"score","integer"','"score","string"'),"type mismatch"),
        (v2.replace('ctx.graph_field("Node","alias","ref:Node");',''),"unmapped graph field"),
        (v2.replace('"ref:Node"','"ref:Unknown"'),"unknown graph target"),
        (v2.replace('"integer","9"','"integer","9","count"'),"ambiguous graph rename"),
        (v2.replace('"ref:Node"','"ref:Other"').replace('ctx.version(2);',
         'ctx.version(2);ctx.graph_field("Other","n","integer");'),"dangling or mistyped"),
    ]
    if backend=="ftlc-native":
        errors.append((v2+PRELUDE+next(iter(BAD)),"compile-error"))
    for bad,error in errors:
        assert edit(file,bad,error)==current
        assert call("heap.read")==[43,7,9]
    edit(file,v2.replace("return 3;","return 4;"))
    assert call("heap.read")==[44,7,9]
    print("PASS cyclic graph, alias, defaults, rename, failed save and rollback",flush=True)
