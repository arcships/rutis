#include <rutis/host.hpp>
#include "../src/paths.hpp"
#include <atomic>
#include <fstream>
#include <iostream>
#include <thread>

using namespace rutis;
using namespace std::chrono_literals;
namespace fs=std::filesystem;
namespace {
void require(bool v,const std::string& what){if (!v) throw std::runtime_error(what);}
template<class F> void rejects(F action,const std::string& part) {
    try {action();}
    catch(const std::exception& e) {
        if (std::string(e.what()).find(part)!=std::string::npos) return;
        throw;
    }
    throw std::runtime_error("expected "+part);
}
fs::path project(const fs::path& dir,const std::string& python,Json rows) {
    auto file=dir/"rutis.json";
    std::ofstream(file)<<Json{{"runtimes",{{"py",{{"python",python}}}}},{"rows",rows}};
    return file;
}
void identity(const fs::path& dir,const std::string& python) {
    std::ofstream(dir/"client.py")<<R"(from rutis import define_plugin
def apply(ctx,config):
    acl=ctx.use("acl")
    class Client:
        def read(self, owner): return acl.identify(owner)
        def nested(self): return ctx.use("forwarder").forward()
    ctx.provide("client",Client())
    ctx.effect(lambda: acl.leave())
plugin=define_plugin(apply,inject=["acl","forwarder"],provides={"client":{"read":"sync","nested":"sync"}})
)";
    auto file=project(dir,python,Json::parse(R"([{"id":"group","group":true,"instanced":true,"config":[
        {"id":"consumer","name":"py:client"}]}])"));
    std::atomic_int live{0},left{0};
    std::shared_ptr<const Caller> old;
    auto auth=Json::parse(R"({"identify":"sync","leave":"sync"})");
    Plugin acl{"access","1",{},[&](Context ctx,const Json&){
        ctx.provide("acl",{auth,[&](const std::string& op,const Json& args)->Json {
            auto who=Context::caller();
            if (!who) return "embedding";
            if (op=="leave") {
                if (who->cleanup && who->owner.ends_with("/consumer")) ++left;
                return nullptr;
            }
            if (who->owner=="forward") return who->owner;
            require(who->active && who->active() && who->row=="consumer" && who->plugin=="py:client","bad identity");
            if (args.at(0)!=who->scope.at(0).at("id")) throw std::runtime_error("wrong tenant");
            if (!old) old=who;
            who->effect([&]{--live;});
            ++live;
            return Json::array({who->owner,who->generation});
        }});
    },Json::object(),{},{},{{"acl",auth}}};
    Json forward={{"forward","sync"}};
    Plugin relay{"forward","1",{"acl"},[&](Context ctx,const Json&){
        ctx.provide("forwarder",{forward,[ctx](auto&,auto&){
            auto who=Context::caller();
            auto result=ctx.call("acl","identify");
            require(Context::caller()==who && who && who->row=="consumer","nested caller corrupted");
            return result;
        }});
    },Json::object(),{},{},{{"forwarder",forward}}};
    Host host({acl,relay});
    host.load(file);
    // Native startup may still be in flight when load() returns. The
    // scoped client requires both providers before it can publish "client".
    const auto deadline=std::chrono::steady_clock::now()+10s;
    for (;;) {
        auto status=host.status();
        const auto& services=status.at("services");
        if (services.contains("acl") && services.contains("forwarder")) break;
        if (std::chrono::steady_clock::now()>=deadline)
            throw std::runtime_error("native policy providers not ready: "+status.dump());
        host.poll(5ms);
    }
    host.create_instance("group","red");
    host.create_instance("group","blue");
    auto read=[&](std::string owner,std::string ask){return host.call_instance(owner,"client","read",Json::array({ask}));};
    auto red=read("red","red");
    auto blue=read("blue","blue");
    require(red.at(0)=="red/consumer" && blue.at(0)=="blue/consumer" && blue.at(1)!=red.at(1),"wrong generation");
    require(host.call_instance("red","client","nested")=="forward","forwarding");
    rejects([&]{read("red","blue");},"wrong tenant");
    require(host.call("acl","identify")=="embedding" && !Context::caller(),"caller escaped");
    host.close_instance("red");
    require(!old->active() && live==1 && left==1,"registration not released: "+std::to_string(live.load())+"/"+std::to_string(left.load()));
    rejects([&]{old->effect([]{});},"expired");
    host.create_instance("group","red");
    require(read("red","red").at(1)!=red.at(1) && read("blue","blue")==blue,"stale identity");
    host.shutdown();
    require(live==0 && left==3,"leaked cleanup");
}
void declarations(const fs::path& dir,const std::string& python) {
    std::ofstream(dir/"announce.py")<<R"(from rutis import define_plugin
def apply(ctx, config):
    class Item:
        def value(self): return config
    ctx.provide(config,Item())
plugin=define_plugin(apply)
)";
    std::ofstream(dir/"declared.py")<<R"(from rutis import define_plugin
def apply(ctx, config):
    class Item:
        def value(self): return 71
    ctx.provide("solid",Item())
plugin=define_plugin(apply,provides={"solid":{"value":"sync"}})
)";
    auto rows=Json::parse(R"([{"id":"first","name":"py:declared"},{"id":"second","name":"py:announce","config":"dynamic"}])");
    auto file=project(dir,python,rows);
    for (auto mode : {Publication::publish,Publication::allow_list,Publication::refuse}) {
        RuntimePolicy policy;
        policy.undeclared=mode;
        policy.allow={"dynamic"};
        policy.per_row=mode!=Publication::publish;
        Host host;
        host.set_runtime_policy(policy);
        host.load(file);
        host.poll(0ms);
        auto state=host.status();
        require(state.at("runtimes").size()==(policy.per_row?2u:1u),state.dump());
        require(host.call("solid","value")==71,"declared name rejected");
        if (mode==Publication::refuse) {
            require(!state.at("services").contains("dynamic") && state.at("rows").at("second").at("state")=="failed",state.dump());
        } else require(host.call("dynamic","value")=="dynamic","allowed name not published");
        if (mode==Publication::allow_list) {
            auto bad=rows;
            bad.at(1)["config"]="unexpected";
            project(dir,python,bad);
            rejects([&]{host.load(file);},"without declaring");
            require(host.call("dynamic","value")=="dynamic" && host.call("solid","value")==71,"candidate escaped");
            project(dir,python,rows);
        }
        rejects([&]{host.set_runtime_policy(policy);},"before load");
    }
}
// Both rows publish a service for the first time *after* sharing a runtime.
void publication_scenario(const fs::path& file);
void dynamic_instances(const fs::path& dir,const std::string& python) {
    std::ofstream(dir/"late.py")<<R"(from rutis import define_plugin
import os
def apply(ctx, config):
    class Item:
        def read(self): return config
    class Control:
        remove = None
        def pid(self): return os.getpid()
        def publish(self):
            self.remove = ctx.provide("item",Item())
        def clear(self):
            self.remove()
    ctx.provide("control",Control())
plugin=define_plugin(apply,provides={"control":{"pid":"sync","publish":"sync","clear":"sync"}})
)";
    auto rows=Json::parse(R"([{"id":"group","group":true,"instanced":true,"config":[
        {"id":"publisher","name":"py:late","config":{"__jsExpr":"with.title"}}]}])");
    publication_scenario(project(dir,python,rows));
}
void publication_scenario(const fs::path& file) {
    Host host;
    RuntimePolicy policy;
    policy.share_loaded_sources=true;
    host.set_runtime_policy(policy);
    host.load(file);
    auto open=[&](std::string id,std::string title){
        host.create_instance("group",id,"",{{"title",title}});
        return host.call_instance(id,"control","pid");
    };
    auto pid=open("alpha","A");
    require(open("beta","B")==pid,"not testing a shared session");
    auto publish=[&](const std::string& id){host.call_instance(id,"control","publish");};
    // Python queues an announcement on its event loop after a synchronous
    // handler returns. Advance the host until the publication is visible.
    auto read=[&](const std::string& id, bool present=true) {
        auto deadline=std::chrono::steady_clock::now()+3s;
        do {
            host.poll(5ms);
            try {
                auto result=host.call_instance(id,"item","read");
                if (present) return result;
            } catch (const std::exception& e) {
                if (std::string(e.what()).find("item is not available")==std::string::npos) throw;
                if (!present) return Json(nullptr);
            }
        } while (std::chrono::steady_clock::now()<deadline);
        throw std::runtime_error(id+" publication timeout "+host.inspect().dump());
    };
    publish("alpha");
    publish("beta");
    require(read("alpha")=="A" && read("beta")=="B","borrowed sibling service");
    require(!host.status().at("services").contains("item"),"instance leaked to root");
    host.call_instance("alpha","control","clear");
    read("alpha",false);
    require(read("beta")=="B","sibling revoked");
    publish("alpha");
    require(read("alpha")=="A","republish");
    host.close_instance("alpha");
    require(open("alpha","C")==pid && read("beta")=="B","sibling restarted");
    publish("alpha");
    require(read("alpha")=="C" && read("beta")=="B","slot reused old publication");
    host.close_instance("beta");
    host.close_instance("alpha");
    auto live=host.inspect().at("resources");
    require(live.at("leases")==0 && live.at("slots")==0 && live.at("wire_rows")==0,live.dump());
    std::cout<<"PASS shared runtime late-bound siblings, withdraw and reuse\n";
}
void greeting(const fs::path& dir,const std::string& python) {
    auto file=project(dir,python,Json::parse(R"([{"id":"item","name":"py:any"}])"));
    auto script=dir/"rutis.py";
    std::ofstream(script)<<R"(import socket,os,sys,time
s=socket.create_connection(("127.0.0.1",int(sys.argv[1].split(":")[-1])))
s.sendall(os.environ["RUTIS_CHANNEL_TOKEN"].encode()+b"\n")
time.sleep(15)
)";
    RuntimePolicy policy;
    policy.greeting=350ms;
    Host h;
    h.set_runtime_policy(policy);
    auto start=std::chrono::steady_clock::now();
    rejects([&]{h.load(file);},"greeting timed out");
    require(std::chrono::steady_clock::now()-start<5s,"unbounded startup");
    policy.greeting=0ms;
    h.set_runtime_policy(policy);
    std::thread stop([&]{std::this_thread::sleep_for(400ms);h.request_stop();});
    try {rejects([&]{h.load(file);},"cancelled");}
    catch (...) {stop.join(); throw;}
    stop.join();
    fs::remove(script);
}
}
int main(int argc,char** argv) {
    try {
        if (argc==2) {
            publication_scenario(detail::full_path(detail::path_of(argv[1])));
            return 0;
        }
        if (argc!=3) return 2;
        fs::path root=detail::full_path(detail::path_of(argv[1]));
        fs::create_directories(root/"delay");
        identity(root,argv[2]);
        declarations(root,argv[2]);
        dynamic_instances(root,argv[2]);
        greeting(root/"delay",argv[2]);
        std::cout<<"PASS scoped caller, nested forwarding and cleanup, publication, process boundaries and greeting\n";
    } catch(const std::exception& e) {std::cerr<<e.what()<<'\n'; return 1;}
}
