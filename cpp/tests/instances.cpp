#include "checked.hpp"
#include <rutis/host.hpp>
#include "../src/loader.hpp"
#include <fstream>
#include <iostream>
#include <sstream>
using namespace rutis;
namespace {
void require(bool ok,const std::string& what) {
    if (!ok) throw std::runtime_error(what);
}
template<class F> void rejects(F fn,const std::string& text) {
    try { fn(); } catch (const std::exception& e) {
        require(std::string(e.what()).find(text)!=std::string::npos,e.what());
        return;
    }
    throw std::runtime_error("expected error: "+text);
}
std::string contents(const fs::path& file) {
    std::ostringstream s;
    s<<std::ifstream(file).rdbuf();
    return s.str();
}
// guarantee: instance/subtrees.5, loader/instance-edits-all-or-none,
// loader/instance-close-leaves-nothing, loader/rows-gate-on-services,
// loader/edit-dry-run-first, loader/apply-failure-rolls-back, loader/row-unload-leaves-nothing,
// events/lifecycle, events/hub-dispatch, events/hub-lifecycle, events/hub-bail
void embedded_module(const fs::path& dir) {
    auto file=dir/"embedded.json";
    std::ofstream(file)<<R"({"rows":[{"id":"sample","name":"embedded:answer"}]})";
    RuntimeRegistry registry;
    registry.add("embedded",[](const std::string& entry,const Json&,const fs::path&){
        return RuntimePlan{entry,{},{},[]{
            return NativeModule{Json{{"provides",{{"answer",{{"get","sync"}}}}}},[](Context ctx,const Json&){
                ctx.provide("answer",{{{"get","sync"}},[](auto&,auto&){return 42;}});
            }};
        }};
    });
    Host host({},registry);
    host.load(file);
    require(host.call("answer","get")==42,"in-process adapter");
    require(host.status().at("runtimes").empty(),"unexpected process");
    host.shutdown();
}
void run(const fs::path& dir,const std::string& python) {
    fs::create_directories(dir);
    for (auto file : {"attempt","started","drained","flat-a","flat-b"}) fs::remove(dir/file);
    auto file=dir/"rutis.json", lower=dir/"base.json";
    std::ofstream(dir/"counter.py")<<R"(from rutis import define_plugin
from pathlib import Path
import asyncio
def apply(ctx, config):
    class Counter:
        n = 0
        def inc(self):
            self.n += 1
            return [config, self.n]
        async def ask(self): return await ctx.serial("from-python", 21)
        def size(self, data): return len(data)
        def large(self): return "x" * (16*1024*1024+1)
    ctx.provide("counter", Counter())
    async def called(): return config
    ctx.on("counter-value", called)
    async def slow():
        Path("started").touch()
        try: await asyncio.sleep(30)
        finally: Path("drained").touch()
    ctx.on("hold", slow)
    # Parallel callbacks in separate processes cannot rely on Windows
    # append writes being atomic. Claim a unique result and reject duplicates.
    heard = False
    def flat():
        nonlocal heard
        assert not heard
        heard = True
        for suffix in ("a", "b"):
            try:
                with Path("flat-"+suffix).open("x") as f: print(config, file=f)
                return
            except FileExistsError:
                pass
        raise AssertionError("extra listener")
    ctx.on("flat", flat)
    def raises(): raise ValueError("listener error")
    ctx.on("remote-failure", raises)
    if config == "bad":
        f = Path("attempt")
        if f.exists(): raise ValueError("second instance rejected")
        f.touch()
plugin = define_plugin(apply, provides={"counter":{"inc":"sync","ask":"async","size":"sync","large":"sync"}})
)";
    std::ofstream(dir/"consume.py")<<R"(from rutis import define_plugin
def apply(ctx, config):
    counter = ctx.use("counter")
    class Read:
        async def inc(self): return counter.inc()
    ctx.provide("read", Read())
plugin=define_plugin(apply, inject=["counter"], provides={"read":{"inc":"async"}})
)";
    std::ofstream(dir/"noop.py")<<"from rutis import define_plugin\nplugin=define_plugin(lambda ctx,config: None)\n";
    std::ofstream(dir/"other.py")<<"from rutis import define_plugin\nplugin=define_plugin(lambda ctx,config: None)\n";
    std::ofstream(lower)<<R"({"rows":[{"id":"base","name":"py:noop"}]})";
    auto doc=Json::parse(R"({"format":1,"observability":{"mode":"metrics"},
      "events":{"counter-value":{"mode":"serial"},"strict":{"mode":"bail","on_mismatch":"error"}},
      "rows":[{"id":"edit","group":true,"config":[]},
        {"id":"g","group":true,"instanced":true,"config":[
          {"id":"counter","name":"py:counter","config":"old","inject":["native-type"]},
          {"id":"nested","group":true,"instanced":true,"config":[{"id":"read","name":"py:consume"}]}
        ]}]})");
    doc["runtimes"]={{"py",{{"python",python}}}};
    std::ofstream(file)<<doc;
    std::vector<Json> events;
    Host host;
    host.on("rutis/row",[&](auto& args,auto&){events.push_back(args.at(0)); return nullptr;});
    host.local_service("native-type");
    host.enable_config_edits(true);
    host.load_layers({lower},file);
    auto edit=[&](std::string method,Json args){return host.call("rutis/loader",method,args);};
    rejects([&]{edit("remove",Json::array({"base"}));},"no such editable");
    require(host.status().at("rows").size()==1,"template applied eagerly");
    rejects([&]{host.create_instance("nested","x");},"no active instance group");
    host.create_instance("g","a");
    require(events.back().at("row")=="counter" && events.back().at("scope").at(0).at("id")=="a" &&
            events.back().at("state")=="running","missing framework event");
    host.create_instance("g","b");
    host.create_instance("nested","c","a");
    auto inc=[&](const std::string& id){return host.call_instance(id,id=="c"?"read":"counter","inc");};
    require(inc("a")==Json::array({"old",1}) && inc("b")==Json::array({"old",1}),"instance isolation");
    require(inc("c")==Json::array({"old",2}),"parent lookup");
    require(host.dispatch("counter-value","serial")=="old","host -> runtime");
    // guarantee: events/hub-flat, events/hub-errors
    host.dispatch("flat","parallel");
    std::string a,b;
    require(bool(std::ifstream(dir/"flat-a")>>a) && bool(std::ifstream(dir/"flat-b")>>b) &&
            a=="old" && b=="old","dispatch skipped a scope");
    rejects([&]{host.dispatch("remote-failure","parallel");},"2 listeners of remote-failure failed");
    rejects([&]{host.dispatch("counter-value","bail");},"AsyncListener");
    rejects([&]{host.dispatch("strict","serial");},"expected bail");
    host.on("from-python",[](auto& args,auto&){return 2*args.at(0).template get<int>();});
    require(host.call_instance("a","counter","ask")==42,"runtime -> host");
    require(host.status().at("calls").at("counter.inc")==3,"missing counters");
    auto value=host.call_instance("b","counter","large");
    require(value.text().size()==16*1024*1024+1 && value.text().back()=='x',"inbound chunks");
    require(host.call_instance("a","counter","size",Json::array({value}))==16*1024*1024+1,"outbound chunks");
    auto notices=events.size();
    auto before=host.status().at("rows");
    auto previous=contents(file);
    rejects([&]{edit("update",Json::array({"counter","bad"}));},"second instance rejected");
    require(events.size()==notices,"staged events escaped rollback");
    require(fs::exists(dir/"attempt") && previous==contents(file) && host.status().at("rows")==before,"partial commit");
    require(inc("c")==Json::array({"old",3}) && inc("b")==Json::array({"old",2}),"rollback replaced state");
    edit("update",Json::array({"counter","new"}));
    require(inc("c")==Json::array({"new",1}) && inc("b")==Json::array({"new",1}),"not all instances updated");
    host.close_instance("a");
    require(host.status().at("instances")==Json::array({"b"}) && inc("b")==Json::array({"new",2}),"cascade close");
    host.set_call_timeout(2s);
    host.dispatch("hold","emit");
    require(fs::exists(dir/"started") && !fs::exists(dir/"drained"),"emit waited for listener");
    require(host.observability_snapshot().at("active_listeners")==1,"active remote listener missing");
    host.close_instance("b");
    bool cancelled=false;
    auto metrics=host.observability_snapshot();
    for (auto& entry : metrics.at("rows"))
        if (entry.at("phase")=="Listener" && entry.at("code_site")==6 && entry.at("cancelled")==1) cancelled=true;
    require(metrics.at("active_listeners")==0 && cancelled,"missing remote cancellation");
    require(events.back().at("state")=="stopped","missing stopped event");
    require(fs::exists(dir/"drained"),"listener not drained");
    host.set_call_timeout(0ms);
    require(host.dispatch("counter-value","serial").is_null(),"listener survived close");
    for (int i=0;i<4;++i) {
        host.create_instance("g","again");
        require(inc("again")==Json::array({"new",1}),"stale generation");
        host.close_instance("again");
        require(host.status().at("rows").size()==1 && host.status().at("runtimes").size()==1,"subtree leaked");
    }
    auto row=Json::parse(R"({"name":"py:noop","id":"item"})");
    edit("create",Json::array({row,"edit",0}));
    edit("set_inject",Json::array({"item",Json::array({"missing"})}));
    require(host.status().at("rows").at("item").at("missing")==Json::array({"missing"}),"shared gate");
    edit("set_inject",Json::array({"item",Json::array()}));
    edit("set_isolate",Json::array({"item",Json{{"counter",true}}}));
    edit("rename_module",Json::array({"item","py:other"}));
    edit("set_disabled",Json::array({"item",true}));
    require(!host.status().at("rows").contains("item"),"disabled row alive");
    edit("move_to",Json::array({"item",nullptr,0}));
    require(Json::parse(contents(file)).at("rows").at(0).at("id")=="item","move lost position");
    previous=contents(file);
    rejects([&]{edit("move_to",Json::array({"edit","edit",0}));},"no such editable");
    rejects([&]{edit("create",Json::array({row,"edit",0}));},"duplicate row");
    require(previous==contents(file),"invalid edit changed disk");
    edit("remove",Json::array({"item"}));
    require(Json::parse(contents(file)).at("rows").size()==2,"immutable layer persisted");
    host.shutdown();
    require(host.status().at("rows").empty() && host.status().at("services").empty(),"shutdown leaked");
}
}
int main(int argc,char** argv) {
    try {
        if (argc<3) throw std::runtime_error("need temp directory and python executable");
        RUTIS_CHECKED(run, argv[1],argv[2]);
        RUTIS_CHECKED(embedded_module, argv[1]);
        if (argc>3 && fs::exists(argv[3])) {
            int count=0;
            RuntimeRegistry registry;
            for (auto& item : fs::directory_iterator(argv[3])) {
                auto file=item.path()/"rutis.json";
                if (fs::exists(file)) { detail::read(file,registry,true); ++count; }
            }
            std::cout<<"Read "<<count<<" persisted host configurations\n";
            require(count>=27,"missing historical fixtures");
        }
    } catch (const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
}
