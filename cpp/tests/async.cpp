#include "checked.hpp"
#include <rutis/host.hpp>
#include <iostream>
#include <thread>

using namespace rutis;
using namespace std::chrono_literals;
namespace {
using Clock=std::chrono::steady_clock;
void require(bool ok,const char* what) {
    if (!ok) throw std::runtime_error(what);
}
struct Gate {
    std::atomic_bool entered{false},release{false},left{false};
    std::atomic_int visits{0};
    void block() {
        ++visits;
        entered=true;
        while (!release.load()) std::this_thread::sleep_for(1ms);
        left=true;
    }
};

template<class Step,class Ready>
void until(Step step,Ready ready) {
    auto deadline=Clock::now()+4s;
    while (!ready()) {
        require(Clock::now()<deadline,"independent work stalled");
        step();
        std::this_thread::sleep_for(1ms);
    }
}
Service number(int n) {
    return {{{"get","sync"}},[n](auto&,auto&){return n;}};
}
Plugin fast() {
    return {"fast","1",{},[](Context ctx,const Json&){ctx.provide("fast",number(42));}};
}
void startup(const char* file) {
    auto gate=std::make_shared<Gate>();
    auto cleaned=std::make_shared<std::atomic_int>(0);
    auto owner=std::this_thread::get_id();
    Plugin slow{"slow","1",{},[gate,owner,cleaned](Context ctx,auto&) {
        require(owner!=std::this_thread::get_id(),"apply on owner");
        ctx.effect([gate,cleaned] { if (gate->left.load()) ++*cleaned; });
        ctx.provide("hidden",number(1));
        gate->block();
    }};
    Plugin reader{"reader","1",{"hidden"},[](Context ctx,auto&) {
        ctx.provide("read",{{{"get","sync"}},[ctx](auto&,auto&){return ctx.call("hidden","get");}});
    }};
    Host host({slow,reader,fast()});
    host.load(file);
    auto step=[&]{host.poll(0ms);};
    until(step,[&]{return gate->entered.load() && host.status().at("services").contains("fast");});
    auto state=host.status();
    require(state.at("rows").at("slow").at("state")=="starting" &&
            !state.at("services").contains("hidden") && !state.at("services").contains("read"),
            "partial publication during apply");
    auto result=host.call_async("fast","get");
    until(step,[&]{return result->done.load();});
    require(result->get()==42 && !gate->left.load(),"host blocked behind slow startup");
    gate->release=true;
    until(step,[&]{return host.status().at("services").contains("read");});
    require(host.call("read","get")==1,"dependent startup failed");
    host.shutdown();
    require(cleaned->load()==1,"startup cleanup");
}
void calls() {
    auto gate=std::make_shared<Gate>();
    auto cleaned=std::make_shared<std::atomic_bool>(false);
    auto owner=std::this_thread::get_id();
    Plugin slow{"slow","1",{},[gate,cleaned,owner](Context ctx,auto&) {
        ctx.effect([gate,cleaned,owner] { *cleaned=gate->left.load() && std::this_thread::get_id()!=owner; });
        ctx.provide("slow",{{{"get","sync"}},[gate,owner](auto&,auto&) {
            require(std::this_thread::get_id()!=owner,"service on owner");
            gate->block();
            return 7;
        }});
    }};
    Core core;
    core.reconcile_async({slow,fast()});
    auto step=[&]{core.poll();};
    until(step,[&]{return core.providers().size()==2;});
    auto blocked=core.call_async("slow","get");
    until(step,[&]{return gate->entered.load();});
    auto second=core.call_async("slow","get");
    auto healthy=core.call_async("fast","get");
    until(step,[&]{return healthy->done.load();});
    require(healthy->get()==42 && !blocked->done.load() && !second->done.load(),"service isolation");
    auto stop=core.dispose("slow");
    auto restart=core.restart("fast");
    until(step,[&]{return restart->done.load();});
    require(!stop->done.load() && !cleaned->load() && blocked->done.load() && second->done.load() &&
            blocked->error=="plugin cancelled" && second->error=="plugin cancelled","invalid in-flight disposal");
    require(core.call("fast","get")==42 && !core.providers().contains("slow"),"unrelated restart");
    gate->release=true;
    until(step,[&]{return stop->done.load();});
    require(gate->visits.load()==1 && cleaned->load() && blocked->error=="plugin cancelled","late return / cleanup race");
}
void lifecycle() {
    auto loading=std::make_shared<Gate>(),timer=std::make_shared<Gate>(),cleanup=std::make_shared<Gate>();
    auto validating=std::make_shared<Gate>();
    auto ticks=std::make_shared<std::atomic_int>(0);
    Plugin a{"a","1",{},[loading](Context ctx,auto&){
        ctx.provide("a",number(0));
        loading->block();
    }};
    Plugin b{"b","1",{},[timer](Context ctx,auto&){ctx.timeout(0ms,[timer]{timer->block();});}};
    Plugin c{"c","1",{},[cleanup](Context ctx,auto&){
        ctx.effect([cleanup]{cleanup->block();throw std::runtime_error("late cleanup");});
    }};
    Plugin d{"d","1",{},[ticks](Context ctx,const Json& config){
        ctx.interval(1ms,[ticks]{++*ticks;});
        ctx.provide("d",number(config.get<int>()));
    },1};
    d.validate_config=[validating](const Json& config){if(config==2) validating->block();};
    Core core;
    auto step=[&]{core.poll();};
    core.reconcile_async({a,b,c,d,fast()});
    until(step,[&]{return loading->entered.load() && timer->entered.load() && ticks->load()>0 &&
                         core.diagnostics().at("c").state==State::running;});
    auto stopA=core.dispose("a"),stopC=core.dispose("c"),update=core.update("d",2);
    until(step,[&]{return cleanup->entered.load() && validating->entered.load();});
    auto before=ticks->load();
    auto stopFast=core.dispose("fast");
    until(step,[&]{return stopFast->done.load() && ticks->load()>before;});
    require(!stopA->done.load() && !stopC->done.load() && !update->done.load() && core.call("d","get")==1,
            "pending operations affected unrelated plugins");
    validating->release=true;
    until(step,[&]{return update->done.load();});
    require(core.call("d","get")==2,"update did not commit");
    loading->release=true;
    timer->release=true;
    cleanup->release=true;
    until(step,[&]{return stopA->done.load() && stopC->done.load();});
    require(!core.providers().contains("a") && stopC->error.find("late cleanup")!=std::string::npos &&
            stopA->error.empty(),"stale activation / shared error");
}
void updating() {
    auto validating=std::make_shared<Gate>();
    Plugin p{"p","1",{},[](Context ctx,const Json& config) {
        ctx.provide("p",number(config.get<int>()));
    },1};
    Plugin q{"q","1",{"p"},[validating](Context ctx,auto&) {
        int value=ctx.call("p","get").get<int>();
        if (value==2) {
            validating->block();
            throw std::runtime_error("bad downstream config");
        }
        ctx.provide("q",number(10*value));
    }};
    Core core;
    core.reconcile({p,q,fast()});
    auto step=[&]{core.poll();};
    auto previous=core.diagnostics().at("q").generation;
    auto bad=core.update("p",2);
    until(step,[&]{return validating->entered.load();});
    require(core.call("p","get")==1 && core.call("q","get")==10,"uncommitted draft leaked");
    auto restart=core.restart("fast");
    until(step,[&]{return restart->done.load();});
    validating->release=true;
    until(step,[&]{return bad->done.load();});
    require(bad->error=="bad downstream config" && core.diagnostics().at("q").generation==previous &&
            core.call("q","get")==10,"failed draft changed live graph");
    auto good=core.update("p",3);
    until(step,[&]{return good->done.load();});
    require(good->error.empty() && core.call("q","get")==30 && core.call("p","get")==3,
            "draft did not promote together");
}
void sync_wait() {
    auto gate=std::make_shared<Gate>();
    Plugin slow{"slow","1",{},[gate](Context ctx,auto&){
        ctx.provide("slow",{{{"get","sync"}},[gate](auto&,auto&){ gate->block(); return 1; }});
    }};
    Core core;
    core.reconcile({fast(),slow});
    std::shared_ptr<const Core::Completion> restart;
    std::thread producer([&]{
        while (!gate->entered.load()) std::this_thread::yield();
        restart=core.restart("fast");
        while (!restart->done.load()) std::this_thread::yield();
        core.dispose("slow");
    });
    std::string error;
    try { core.call("slow","get"); } catch (const std::exception& e) { error=e.what(); }
    producer.join();
    gate->release=true;
    require(error=="plugin cancelled" && restart->error.empty() && core.call("fast","get")==42,
            "sync caller stopped lifecycle progress");
}
void nested() {
    auto gate=std::make_shared<Gate>();
    auto parent_cleaned=std::make_shared<std::atomic_bool>(false);
    Plugin p{"p","1",{},[gate,parent_cleaned](Context ctx,auto&) {
        ctx.effect([parent_cleaned]{ *parent_cleaned=true; });
        ctx.provide("p",{{{"get","sync"}},[gate](auto&,auto&){ gate->block(); return 1; }});
    }};
    Plugin q{"q","1",{"p"},[](Context ctx,auto&) {
        ctx.provide("q",{{{"get","sync"}},[ctx](auto&,auto&){return ctx.call("p","get");}});
    }};
    Core core;
    core.reconcile({p,q,fast()});
    auto step=[&]{core.poll();};
    auto value=core.call_async("q","get");
    until(step,[&]{return gate->entered.load();});
    auto stop=core.dispose("q");
    until(step,[&]{return stop->done.load();});
    require(value->done.load() && value->error=="plugin cancelled" && core.call("fast","get")==42,
            "nested wait ignored consumer cancellation");
    require(!parent_cleaned->load(),"cancelled another generation");
    gate->release=true;
    core.shutdown();
    require(parent_cleaned->load(),"provider cleanup lost");
}
void validation(const char* file) {
    auto owner=std::this_thread::get_id();
    Plugin p{"pending","1",{"fast"},[](Context ctx,const Json& value){
        ctx.provide("current",number(value.get<int>()));
    },1};
    p.validate_config=[owner](const Json& config) {
        require(std::this_thread::get_id()!=owner,"validation ran on owner");
        if (config==2) throw std::runtime_error("invalid candidate");
    };
    Core core;
    core.reconcile({p});
    auto update=core.update("pending",2);
    until([&]{core.poll();},[&]{return update->done.load();});
    require(update->error=="invalid candidate" && !core.providers().contains("current"),"waiting row validation");
    p.config=2;
    Host host({p});
    try { host.check(file); }
    catch (const std::exception& e) {
        require(std::string(e.what())=="invalid candidate","host validator result");
        return;
    }
    throw std::runtime_error("check skipped native validation");
}
void abandoned() {
    auto gate=std::make_shared<Gate>();
    auto cleaned=std::make_shared<std::atomic_int>(0);
    auto parent=std::make_shared<std::atomic_int>(0);
    {
        Core core;
        core.reconcile_async({{"parent","1",{},[parent,cleaned](Context ctx,auto&){
            ctx.effect([parent,cleaned]{ *parent=cleaned->load()==1 ? 1 : -1; });
            ctx.provide("resource",number(1));
        }},{"stuck","1",{"resource"},[gate,cleaned](Context ctx,auto&){
            ctx.effect([cleaned]{ ++*cleaned; });
            gate->block();
            require(ctx.cancelled(),"abandoned generation still active");
            ctx.provide("late",number(0));
        }},fast()});
        until([&]{core.poll();},[&]{return gate->entered.load() && core.providers().contains("fast");});
        core.shutdown(50ms);
        auto failures=core.take_errors();
        require(failures.size()==2,"abandoned tasks must be diagnosed");
        require(!gate->left.load() && cleaned->load()==0 && parent->load()==0,"shutdown joined or raced blocked apply");
        core.reconcile({fast()});
        require(core.call("fast","get")==42,"fresh loop after abandoned work");
    }
    gate->release=true;
    until([]{},[&]{return cleaned->load()==1 && parent->load()==1;});
}
}
int main(int argc,char** argv) {
    try {
        require(argc==2,"expected empty project fixture");
        RUTIS_CHECKED(startup, argv[1]);
        RUTIS_CHECKED(calls);
        RUTIS_CHECKED(lifecycle);
        RUTIS_CHECKED(sync_wait);
        RUTIS_CHECKED(nested);
        RUTIS_CHECKED(updating);
        RUTIS_CHECKED(validation, argv[1]);
        RUTIS_CHECKED(abandoned);
    } catch (const std::exception& e) { std::cerr<<e.what()<<'\n';return 1; }
}
