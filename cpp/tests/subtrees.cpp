#include <rutis/host.hpp>
#include <atomic>
#include <fstream>
#include <iostream>
#include <thread>

using namespace rutis;
using namespace std::chrono_literals;
namespace fs=std::filesystem;
namespace {
void require(bool condition,const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}
template<class Fn> void rejects(Fn action, const std::string& fragment) {
    try { action(); }
    catch (const std::exception& e) {
        if (std::string(e.what()).find(fragment)!=std::string::npos) return;
        throw;
    }
    throw std::runtime_error("unexpected success: "+fragment);
}
struct Owner {
    std::atomic_int& live;
    explicit Owner(std::atomic_int& count):live(count) {++live;}
    ~Owner(){--live;}
};
Json stable(Host& host) {
    auto until=std::chrono::steady_clock::now()+5s;
    for (;;) {
        host.poll(0ms);
        auto stats=host.inspect().at("resources");
        auto& core=stats.at("core");
        if (core.at("active")==0 && core.at("retiring")==0 && core.at("queued")==0) return stats;
        if (std::chrono::steady_clock::now()>=until) throw std::runtime_error(stats.dump());
        std::this_thread::yield();
    }
}
std::string bytes(const fs::path& file) {
    std::ifstream stream(file,std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(stream),std::istreambuf_iterator<char>());
}
void exercise(const fs::path& dir) {
    fs::create_directories(dir);
    auto file=dir/"rutis.json";
    std::ofstream(file)<<R"({
      "rows":[{"id":"outer","group":true,"instanced":true,"with":{"allow":true},"config":[
        {"id":"source","name":"test:provider",
          "config":{"title":{"__jsExpr":"with.title"},"allow":{"__jsExpr":"with.allow"}}},
        {"id":"inner","group":true,"instanced":true,"config":[
          {"id":"child","name":"test:reader","inject":[{"__jsExpr":"dependency"}],
           "config":{"title":{"__jsExpr":"with.title"},"parent":{"__jsExpr":"with.parent"}}}
        ]}
      ]}]
    })";
    std::atomic_int alive{0},starts{0};
    int evaluations=0;
    RuntimeRegistry registry;
    registry.add("test",[&](const std::string& name,auto&,auto&){
        return RuntimePlan{name,{},{},[&,name]{
            auto service=name=="reader"?"read":"title";
            return NativeModule{Json{{"provides",{{service,{{"get","sync"}}}}}},
                [&,name,service](Context ctx,const Json& config) {
                    auto owner=std::make_shared<Owner>(alive);
                    ctx.effect([owner]{});
                    ctx.on("event",[owner](auto&){return nullptr;});
                    ctx.timeout(1h,[owner]{});
                    if (name=="reader") ++starts;
                    if (config.value("allow",true)==false && config.at("title")=="B")
                        throw std::runtime_error("rejected B");
                    ctx.provide(service,{{{"get","sync"}},[config,ctx,name,owner](auto&,auto&)->Json {
                        if (name=="reader")
                            return Json::array({config.at("title"),config.at("parent"),ctx.call("title","get")});
                        return config.at("title");
                    }});
                }};
        }};
    });
    Host host({},registry);
    host.enable_config_edits(true);
    host.set_evaluator([&](const std::string& expr,const Host::Evaluation& e)->Json {
        require(expr=="dependency" && e.scope.size()==2 && e.row.ends_with("/child"),"wrong evaluation scope");
        ++evaluations;
        return "title";
    });
    host.load(file);
    auto open=[&] {
        host.create_instance("outer","a",{},{{"title","A"},{"parent",31}});
        host.create_instance("inner","i","a",{{"title","I"}});
    };
    auto read=[&]{return host.call_instance("i","read","get",Json::array());};
    rejects([&]{host.create_instance("outer","bad");},"unknown instance value");
    host.call("rutis/loader","create_instance",Json::array({"outer","b",Json{{"title","B"}}}));
    open();
    require(read()==Json::array({"I",31,"A"}) && host.call_instance("b","title","get",Json::array())=="B",
            "with shadow or parent lookup");
    auto before=bytes(file);
    auto status=host.status();
    rejects([&]{host.call("rutis/loader","update",Json::array({"outer",Json{{"with",{{"allow",false}}}}}));},"rejected B");
    require(host.status()==status && bytes(file)==before && read()==Json::array({"I",31,"A"}),"partial subtree rollback");
    auto launches=starts.load();
    host.load(file,{"source"});
    require(starts==launches+1 && read()==Json::array({"I",31,"A"}),"nested rebuild count");
    auto sibling=host.status().at("rows").at("b/source");
    host.close_instance("a");
    auto baseline=stable(host);
    require(alive==1,"first close leaked");
    for (int i=0;i<1000;++i) {
        open();
        require(read()==Json::array({"I",31,"A"}) && alive==3,"subtree activation");
        if (i%3==0) host.close_instance("i");
        if (i%3==1) host.call("rutis/loader","close_instance",Json::array({"a"}));
        else host.close_instance("a");
        auto current=stable(host);
        if (current!=baseline) throw std::runtime_error("subtree residue: "+current.dump()+" expected "+baseline.dump());
        require(host.status().at("rows").at("b/source")==sibling,"sibling reset");
        require(alive==1,"subtree owner retained at round "+std::to_string(i));
    }
    host.close_instance("b");
    host.shutdown();
    require(alive==0 && host.status().at("instances").empty() && evaluations>=1000,"final release");
    std::cout<<"PASS subtrees rounds=1000 live=0 active_sibling_baseline="<<baseline.dump()<<'\n';
}
// A custom executor may keep copies of finished callables for accounting.
// The owner must release the generation even while these copies still exist.
struct RecordingExecutor final : Executor {
    std::vector<Cleanup> history;
    std::vector<std::thread> workers;
    void submit(Cleanup fn) override {
        history.push_back(fn);
        workers.emplace_back(std::move(fn));
    }
    void join() {
        for (auto& thread : workers) if (thread.joinable()) thread.join();
    }
    ~RecordingExecutor() override {join();}
};
void completed_tasks() {
    auto executor=std::make_shared<RecordingExecutor>();
    Core core(executor);
    std::weak_ptr<int> published;
    std::atomic_int cleanups{0};
    Plugin parent{"parent","1",{},[&](Context ctx,const Json&) {
        auto value=std::make_shared<int>(7);
        published=value;
        ctx.provide("title",{{{"get","sync"}},[value](auto&,auto&){return *value;}});
    }};
    Plugin child{"child","1",{"title"},[&](Context ctx,const Json&) {
        ctx.effect([ctx,&cleanups]{
            if (ctx.call("title","get")==7) ++cleanups;
        });
    }};
    core.reconcile_transactional({parent,child});
    require(!published.expired(),"provider released before retirement");
    core.reconcile_transactional({});
    while (core.pending()) core.poll();
    executor->join();
    require(cleanups==1 && !executor->history.empty(),"dependent lost its provider during cleanup");
    require(published.expired(),"completed executor callback retained retired service");
    std::cout<<"PASS completed executor copies release the retired service\n";
}
void dynamic_instances() {
    RuntimeRegistry registry;
    registry.add("scope",[](const std::string& name,auto&,auto&) {
        return RuntimePlan{name,{},{},[name] {
            if (name=="reader") return NativeModule{
                Json{{"inject",Json::array({"item"})},{"provides",{{"read",{{"get","sync"}}}}}},
                [](Context ctx,const Json&){
                    ctx.provide("read",{{{"get","sync"}},[ctx](auto&,auto&){return ctx.call("item","get");}});
                }};
            return NativeModule{
                Json{{"announces",true},{"provides",{{"control",{{"set","sync"},{"clear","sync"}}}}}},
                [](Context ctx,const Json& config) {
                    auto set=[ctx](Json value) {
                        ctx.provide("item",{{{"get","sync"}},[value](auto&,auto&){return value;}});
                    };
                    if (config.is_string()) set(config);
                    ctx.provide("control",{{{"set","sync"},{"clear","sync"}},[ctx,set](auto& method,auto& args){
                        if (method=="set") set(args.at(0));
                        else ctx.withdraw("item");
                        return nullptr;
                    }});
                }};
        }};
    });
    Host host({},registry);
    host.load_document(Json::parse(R"({"rows":[{"id":"tenant","group":true,"instanced":true,"config":[
        {"id":"publisher","name":"scope:provider","config":{"__jsExpr":"with.title"}},
        {"id":"session","group":true,"instanced":true,"config":[
          {"id":"override","name":"scope:provider"},{"id":"reader","name":"scope:reader"}
        ]}
    ]}]})"));
    host.register_service("item",{{{"get","sync"}},[](auto&,auto&){return "root";}});
    host.create_instance("tenant","a","",{{"title","A"}});
    host.create_instance("tenant","b","",{{"title","B"}});
    host.create_instance("session","i","a");
    host.create_instance("session","j","b");
    stable(host);
    auto verify=[&](const std::string& value) {
        stable(host);
        require(host.call_instance("i","read","get")==value,"reader did not follow nearest dynamic binding");
        require(host.call_instance("i","item","get")==value,"host and child disagree");
        require(host.call_instance("j","read","get")=="B","sibling publication crossed scopes");
        require(host.call("item","get")=="root","dynamic publication leaked to root");
    };
    auto sibling=host.status().at("rows").at("j/reader").at("generation");
    verify("A");
    host.call_instance("i","control","set",Json::array({"private"}));
    verify("private");
    auto hidden=host.status().at("rows").at("i/reader").at("generation");
    host.call_instance("a","control","clear");
    verify("private");
    require(host.status().at("rows").at("i/reader").at("generation")==hidden,"shadowed parent restarted reader");
    host.call_instance("i","control","clear");
    verify("root");
    host.call_instance("a","control","set",Json::array({"again"}));
    verify("again");
    host.close_instance("a");
    stable(host);
    require(host.status().at("rows").at("j/reader").at("generation")==sibling,"sibling restarted");
    host.close_instance("b");
    stable(host);
    require(host.call("item","get")=="root","closed instance left a binding");
    std::cout<<"PASS dynamic service shadow, sibling, parent and root fallback\n";
}
void failed_cleanup() {
    Core core;
    Plugin row{"a","1",{},[](Context c,auto&){
        c.provide("n",{{{"get","sync"}},[](auto&,auto&){return 4;}});
    }};
    core.reconcile_transactional({row});
    auto bad=row;
    bad.revision="2";
    bad.apply=[](Context c,auto&){
        c.effect([]{throw std::runtime_error("restore fault");});
        throw std::runtime_error("trial fault");
    };
    rejects([&]{core.reconcile_transactional({bad});},"RollbackFailed: a: trial fault | a: cleanup failed: restore fault");
    require(core.call("n","get")==4 && core.take_errors().size()==1,"rollback error lost previous service");
    row.revision="3";
    core.reconcile_transactional({row});
    require(core.call("n","get")==4,"next edit after rollback failed");
    std::cout<<"PASS ApplyFailed + RollbackFailed retained=4\n";
}
}
int main(int argc,char** argv) {
    try {
        if (argc!=2) return 2;
        completed_tasks();
        dynamic_instances();
        failed_cleanup();
        exercise(argv[1]);
    } catch (const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
}
