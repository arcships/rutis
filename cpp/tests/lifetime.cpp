#include <rutis/host.hpp>
#include <iostream>
#include <optional>
#include <thread>

using namespace rutis;
using namespace std::chrono_literals;
namespace {
using Clock=std::chrono::steady_clock;
void check(bool ok,const std::string& why) {
    if (!ok) throw std::runtime_error(why);
}
template<class Step,class Condition>
void until(Step step,Condition ready) {
    auto end=Clock::now()+5s;
    while (!ready()) {
        check(Clock::now()<end,"test deadline");
        step();
        std::this_thread::sleep_for(1ms);
    }
}
Service value(int n) {return {{{"get","sync"}},[n](auto&,auto&){return n;}};}
void visibility() {
    std::atomic_int before{0},after{0},consumers{0},starts{0};
    std::atomic_bool block{true},entered{false};
    Core core;
    Plugin p{"p","1",{},[&](Context c,auto&){
        int id=++starts;
        c.effect([&,c]{ if (!c.has("n")) ++after; });
        c.provide("n",value(76+id));
        c.effect([&,c,id]{
            if (c.has("n") && c.methods("n").at("get")=="sync" &&
                c.call("n","get")==76+id && consumers.load()>=id) ++before;
            entered=true;
            while (block.load()) std::this_thread::sleep_for(1ms);
        });
    }};
    Plugin child{"child","1",{"n"},[&](Context c,auto&){
        c.effect([&,c]{
            if (c.has("n") && c.call("n","get")==77+consumers.load()) ++consumers;
        });
    }};
    p.isolate["n"]=child.isolate["n"]="private";
    core.reconcile_transactional({p,child});
    auto op=core.restart("p");
    until([&]{core.poll();},[&]{return entered.load();});
    bool refused=false;
    try {core.call_scoped("n","private","get",Json::array());}
    catch (const std::exception&) {refused=true;}
    block=false;
    check(refused,"external access during cleanup");
    until([&]{core.poll();},[&]{return op->done && !core.pending();});
    check(op->error.empty() && core.call_scoped("n","private","get",Json::array())==78,"generation lost");
    p.revision="2";
    core.reconcile_transactional({p,child});
    check(core.call_scoped("n","private","get",Json::array())==79,"late cleanup withdrew new service");
    core.shutdown();
    check(before==3 && after==3 && consumers==3 && core.take_errors().empty(),"cleanup visibility or order");
    std::cout<<"PASS cleanup self=77 withdrawn=3 dependents=3\n";
}
void retry() {
    int runs=0;
    std::optional<Context> source;
    Plugin p{"provider","1",{},[&](Context c,auto&){source=c;c.provide("n",value(1));}};
    Plugin reader{"reader","1",{"n"},[&](Context c,auto&){
        ++runs;
        c.require("n",[](const Json& methods){return methods.contains("get");});
    }};
    reader.optional={"optional"};
    Core core;
    core.reconcile_transactional({p,reader});
    core.fail("reader","transient");
    source->provide("optional",value(2));
    core.settle();
    source->withdraw("n");
    core.settle();
    check(runs==1 && core.diagnostics().at("reader").state==State::failed,"spurious retry");
    source->provide("n",{{{"other","sync"}},[](auto&,auto&){return 0;}});
    core.settle();
    for (int i=0;i<20;++i) core.poll();
    check(runs==2 && core.diagnostics().at("reader").missing.contains("n"),"rejected check busy loop");
    source->withdraw("n");
    source->provide("n",value(3));
    core.settle();
    check(runs==3 && core.diagnostics().at("reader").state==State::running,"missing replacement");
    core.fail("reader","transient");
    auto restart=core.restart("provider");
    core.settle();
    check(restart->done && restart->error.empty() && runs==4 &&
          core.diagnostics().at("reader").state==State::running,"required generation did not retry");
    reader.revision="2";
    reader.apply=[&](Context c,auto&){
        ++runs;
        source->withdraw("n");
        (void)c.has("n");
        throw std::runtime_error("real error");
    };
    core.reconcile({p,reader});
    auto diag=core.diagnostics().at("reader");
    check(runs==5 && diag.state==State::failed && diag.error=="real error","unrelated failure hidden");
    std::cout<<"PASS required generation retry optional=ignored check=pending error=failed\n";
}
void calls(const char* project) {
    std::atomic_int written{0};
    std::atomic_bool entered{false},release{false},cancelled{false};
    Plugin p{"p","1",{},[&](Context c,auto&){
        c.provide("probe",{{{"slow","sync"},{"block","sync"},{"fast","sync"}},[&,c](auto& method,auto&){
            if (method=="slow") std::this_thread::sleep_for(1100ms);
            if (method=="block") {
                auto token=c.cancellation();
                entered=true;
                while (!release.load()) std::this_thread::sleep_for(1ms);
                cancelled=token.cancelled() && c.cancelled();
                ++written;
            }
            return 42;
        }});
    }};
    Core core;
    core.reconcile_transactional({p});
    check(core.call("probe","slow")==42,"implicit deadline");
    core.set_call_timeout(150ms);
    auto first=core.call_async("probe","block");
    until([&]{core.poll();},[&]{return entered.load();});
    auto second=core.call_async("probe","block");
    until([&]{core.poll();},[&]{return first->done && second->done;});
    release=true;
    check(first->error.find("outcome unknown")!=std::string::npos &&
          second->error.find("not started")!=std::string::npos,"timeout outcome");
    core.set_call_timeout(0ms);
    check(core.call("probe","fast")==42 && written==1 && cancelled,"late return, replay, cancellation");
    entered=false;
    release=false;
    first=core.call_async("probe","block");
    until([&]{core.poll();},[&]{return entered.load();});
    second=core.call_async("probe","block");
    second->cancelled->store(true);
    first->cancelled->store(true);
    until([&]{core.poll();},[&]{return first->done && second->done;});
    check(first->error.find("cancelled (outcome unknown)")!=std::string::npos &&
          second->error.find("cancelled (not started)")!=std::string::npos,"client cancellation outcome");
    release=true;
    check(core.call("probe","fast")==42 && written==2 && cancelled,"replayed cancelled job");
    core.shutdown();
    Host host({p});
    host.load(project);
    until([&]{host.poll(1ms);},[&]{return host.status().at("services").contains("probe");});
    check(host.call("probe","slow")==42,"default host deadline");
    host.set_call_timeout(0ms);
    check(host.call("probe","slow")==42,"explicit unlimited");
    host.shutdown();
    std::cout<<"PASS defaults core=42 host=42 zero=42 late_writes=1 replays=0\n";
}
void shutdown(const char* project) {
    std::atomic_int cleaned{0};
    std::atomic_uint registered_at{0};
    Plugin p{"delayed","1",{},[&](Context c,auto&){
        registered_at=__LINE__+1;
        c.effect([&]{std::this_thread::sleep_for(375ms);++cleaned;});
        c.provide("ready",value(1));
    }};
    Core core;
    core.reconcile_transactional({p});
    core.shutdown();
    check(cleaned==1 && core.take_errors().empty(),"early core return");
    Host h({p});
    h.load(project);
    until([&]{h.poll(1ms);},[&]{return h.status().at("services").contains("ready");});
    h.shutdown(3s);
    check(cleaned==2,"early host return");
    core.reconcile_transactional({p});
    core.shutdown(20ms);
    auto errors=core.take_errors();
    check(errors.size()==1,"timeout count");
    auto matches=[&](std::string file,unsigned line) {
        auto message=errors.front();
        for (auto& c : message) if (c=='\\') c='/';
        return message.starts_with("delayed: native shutdown timed out during cleanup registered at ") &&
               message.find("tests/"+file+":"+std::to_string(line)+":")!=message.npos;
    };
    check(matches("lifetime.cpp",registered_at.load()) && !matches("lifetime.cpp",registered_at.load()+1) &&
          !matches("other.cpp",registered_at.load()),errors.front().c_str());
    until([]{},[&]{return cleaned==3;});
    std::cout<<"PASS cleanup core=done host=done late=isolated\n";
}
}
int main(int argc,char** argv) {
    try {
        if (argc!=2) return 2;
        visibility();retry();calls(argv[1]);shutdown(argv[1]);
    } catch (const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
}
