#include "checked.hpp"
#include <rutis/host.hpp>
#include "../src/session.hpp"
#include <atomic>
#include <deque>
#include <iostream>
#include <optional>
#include <thread>

using namespace rutis;
using namespace std::chrono_literals;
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

// guarantee: core/D6, core/D7, core/D28, core/D32, core/features.errors
void lifecycle() {
    std::vector<std::string> log;
    Disposer handle;
    int calls=0;
    std::optional<Cancellation> token;
    Plugin p{"row","1",{},[&](Context ctx,const Json& config) {
        token=ctx.cancellation();
        require(!token->cancelled(),"token reused after restart");
        log.push_back(config.text());
        ctx.effect([&,c=*token] { log.push_back(c.cancelled() ? "first" : "bad"); });
        handle=ctx.effect([&] { ++calls; throw std::runtime_error("record error"); });
        ctx.effect([&,ctx] {log.push_back(ctx.cancelled() ? "last" : "bad");});
    },"a"};
    std::vector<std::string> stages;
    p.observe=[&](const Diagnostic& d) {
        if (d.state==State::stopping) stages.push_back("unloading");
        if (d.state==State::disposed) stages.push_back(log.back());
    };
    p.validate_config=[](auto& config){ if(config=="bad") throw std::runtime_error("invalid candidate"); };
    Core core;
    core.reconcile({p});
    auto first=*token;
    auto early=handle;
    auto join=[early]{rejects([&]{early.dispose();},"record error");};
    std::thread worker(join);
    join();
    worker.join();
    auto bad=core.update("row","bad");
    core.settle();
    require(bad->done && bad->error=="invalid candidate" && !first.cancelled(),"validation changed current row");
    core.take_errors();
    core.restart("row");
    core.update("row","b");
    core.settle();
    require(first.cancelled() && !token->cancelled(),"per-generation cancellation");
    core.shutdown();
    join();
    require(calls==3 && core.take_errors().size()==3,"cleanup must join each generation");
    require(stages==std::vector<std::string>{"unloading","first","unloading","first","unloading","first"},
            "disposed published before cleanup finished");
    // A transactional update stages b before retiring the second a.
    require(log==std::vector<std::string>{"a","last","first","a","b","last","first","last","first"},"cleanup order");
}

// guarantee: core/typed.lost-dependency-pending, core/D21, core/D22
void lost() {
    std::optional<Context> source;
    auto publish=[&] { source->provide("number",{{{"get","sync"}},[](auto&,auto&){return 42;}}); };
    Plugin provider{"p","1",{},[&](Context ctx,auto&){source=ctx;publish();}};
    int runs=0;
    Plugin reader{"r","1",{"number"},[&](Context ctx,auto&) {
        if (++runs==1) source->withdraw("number");
        require(ctx.call("number","get")==42,"binding");
    }};
    Core core;
    core.reconcile({provider,reader});
    require(core.diagnostics().at("r").missing.contains("number"),"lost dependency should wait");
    publish();
    core.settle();
    require(runs==2 && core.diagnostics().at("r").state==State::running,"missing reactivation");
}

// guarantee: sdk/managed-timers
void timers() {
    int ticks=0;
    Disposer cancel;
    Core core;
    core.reconcile({{"t","1",{},[&](Context ctx,auto&){
        ctx.timeout(0ms,[&]{++ticks;});
        ctx.timeout(0ms,[]{throw std::runtime_error("timer error");});
        ctx.timeout(1h,[&]{ticks+=100;});
        cancel=ctx.interval(1ms,[&]{++ticks;cancel.dispose();});
    }}});
    core.settle();
    std::this_thread::sleep_for(8ms);
    core.settle();
    cancel.dispose();
    core.shutdown();
    core.settle();
    require(ticks==2 && core.take_errors().size()==1,"managed timer lifetime");
}

void managed_intervals() {
    using Clock=std::chrono::steady_clock;
    Disposer stop,queued;
    std::atomic_int ticks=0,once=0,inside=0;
    std::atomic_bool started=false,exited=false;
    std::optional<Context> ctx;
    Core core;
    auto until=[&](auto ready) {
        auto end=Clock::now()+10s;
        do {
            core.poll();
            if (ready()) return;
            std::this_thread::sleep_for(1ms);
        } while (Clock::now()<end);
        throw std::runtime_error("timer did not finish");
    };
    core.reconcile({{"timer","1",{},[&](Context owner,auto&){
        ctx=owner;
        rejects([&]{owner.interval(0ms,[]{});},"invalid timer");
        rejects([&]{owner.timeout(std::chrono::milliseconds::max(),[]{});},"timer out of range");
        owner.timeout(0ms,[&]{++once;queued.dispose();queued.dispose();});
        queued=owner.timeout(0ms,[&]{once+=100;});
        owner.timeout(0ms,[]{throw std::runtime_error("bad tick");});
        // A stateful callback must not be copied anew on each tick.
        stop=owner.interval(1ms,[&,n=0]() mutable {
            require(++inside==1,"overlapping interval");
            std::this_thread::sleep_for(15ms);
            ++n;
            if (n==3) { stop.dispose(); stop.dispose(); }
            --inside;
            ticks=n;
        });
    }},{"sibling","1",{},[](Context owner,auto&){
        owner.provide("health",{{{"get","sync"}},[](auto&,auto&){return 42;}});
    }}});
    until([&]{return ticks==3 && core.resources().at("timers")==0;});
    core.settle();
    auto errors=core.take_errors();
    require(once==1 && ticks==3 && errors.size()==1 &&
            errors.at(0).find("timer: timer failed: bad tick")!=std::string::npos,"timer errors");
    auto resources=core.inspect().at("timer").at("resources");
    require(resources.at("timers")==0 && resources.at("cleanups")==0,"completed callbacks retained");
    ctx->timeout(0ms,[&,token=ctx->cancellation()]{
        started=true;
        auto end=Clock::now()+10s;
        while (!token.cancelled() && Clock::now()<end) std::this_thread::sleep_for(1ms);
        exited=token.cancelled();
    });
    ctx->timeout(1h,[&]{once+=100;});
    until([&]{return started.load();});
    auto done=core.dispose("timer");
    until([&]{return done->done.load();});
    require(done->error.empty() && exited && once==1 && ticks==3 && core.resources().at("timers")==0,
            "timer ran after disposal");
    require(core.call("health","get")==42,"timer cancelled a sibling");
    core.shutdown();
}

// guarantee: events/one-bus, events/hub-errors, events/hub-bail, core/D30
void events() {
    Host host;
    std::string log;
    auto first=host.on("pick",[&](auto&,auto&){log+="a";return 7;});
    host.on("pick",[&](auto&,auto&){log+="b";host.off(first);return false;},true);
    require(host.dispatch("pick","bail").is_null() && log=="b","removed snapshot entry ran");
    host.on("pick",[](auto&,auto&){return 42;});
    require(host.dispatch("pick","serial")==42,"serial result");
    Host::Next expired;
    host.on("wrap",[&](auto&,auto& next){
        expired=next;
        auto answer=next();
        rejects([&]{next();},"WaterfallNext");
        return answer;
    });
    host.on("wrap",[](auto&,auto&){return "inner";});
    require(host.dispatch("wrap","waterfall")=="inner","waterfall");
    rejects([&]{expired();},"expired");
    for (auto name : {"left","right"}) host.on("err",[name](auto&,auto&)->Json {throw std::runtime_error(name);});
    bool caught=false;
    try { host.dispatch("err","parallel"); }
    catch (const RemoteError& e) {
        auto& nodes=e.error.at("graph").at("nodes");
        caught=nodes.at(0).at("errors").size()==2 && nodes.at(1).at("message")=="left" &&
               nodes.at(2).at("message")=="right";
    }
    require(caught,"ordered errors");
    host.dispatch("err","emit");
    require(host.dispatch("pick","serial")==42,"listener took down host");
}

struct Wire : Transport {
    std::deque<Json> incoming;
    std::vector<Json> sent;
    Wire() {
        incoming.push_back({{"op","hello"},{"version",5},{"endpoint","peer"},{"capabilities",{"runtime"}}});
    }
    void send_line(const std::string& s) override {sent.push_back(Json::parse(s));}
    bool ready() const override {return !incoming.empty();}
    bool read_line(std::string& s,Millis) override {
        if (incoming.empty()) return false;
        s=incoming.front().dump();
        incoming.pop_front();
        return true;
    }
};

// guarantee: bridge/grant-rollback, bridge/sync-wait-cycle-refused,
// bridge/in-flight-call-fails-once, bridge/no-call-on-a-dead-session, boundary/5.6, boundary/5.8
void concurrent_unload() {
    Core core;
    std::atomic_bool applying{false},leaving{false};
    int cleaned=0;
    std::shared_ptr<const Core::Completion> first,second;
    Plugin p{"pending","1",{},[&](Context ctx,const Json&) {
        auto token=ctx.cancellation();
        ctx.effect([&] {
            require(leaving.load(),"cleanup overlapped apply");
            ++cleaned;
            throw std::runtime_error("shared cleanup failure");
        });
        applying=true;
        while (!token.cancelled()) std::this_thread::yield();
        leaving=true;
    }};
    std::thread producer([&] {
        while (!applying.load()) std::this_thread::yield();
        first=core.dispose("pending");
    });
    std::thread observer([&] {
        while (!applying.load()) std::this_thread::yield();
        second=core.dispose("pending");
    });
    core.reconcile({p});
    producer.join();
    observer.join();
    require(first==second && !first->done.load(),"concurrent dispose was not joined");
    core.settle();
    require(first->done.load() && first->error.find("shared cleanup failure")!=std::string::npos &&
            cleaned==1 && core.diagnostics().empty(),"dispose did not drain the cancelled generation");
}
void cancel_forwarded() {
    References refs;
    Wire caller,callee;
    Session* upstream=nullptr;
    Session downstream(callee,"peer","host",2,refs,{},[&](Millis){upstream->receive();});
    downstream.set_timeout(500ms);
    Session session(caller,"peer","host",1,refs,
        [&](auto&,auto&,auto&){return downstream.control("pending");},[](Millis){});
    upstream=&session;
    caller.incoming.push_back({{"op","invoke"},{"id","peer:1"},{"target",""},{"method","outer"},
        {"path",Json::array()},{"args",{{"type","data"},{"value",Json::array()}}}});
    caller.incoming.push_back({{"op","cancel"},{"id","peer:1"}});
    session.receive();
    require(callee.sent.size()==3 && callee.sent.back().at("op")=="cancel","downstream not cancelled");
    require(caller.sent.size()==2 && caller.sent.back().at("op")=="ack","cancel completed twice");
    callee.incoming.push_back({{"op","return"},{"id",callee.sent.back().at("id")},
        {"value",{{"type","data"},{"value",1}}}});
    downstream.receive();
    require(downstream.fault.empty(),"late result faulted session");
}
void protocol() {
    // The Rust wait graph's listener-over-a-wait case. A stacked C has
    // called A. A second entry in A now attempts an unrelated call to C.
    WaitGraph waits;
    waits.add("a/","a/host:1",{"c/node:1"},true,true,false);
    waits.add("b/","b/host:1",{"c/node:1","a/host:1","a/py:1"},false,false,false);
    waits.add("a/","a/host:2",{},true,true,true);
    rejects([&]{waits.add("c/","c/host:1",{"a/host:2","a/py:2"},true,false,false);},"SyncWaitCycle");
    waits.add("c/","c/host:2",{"c/node:1","a/host:1","a/py:3"},true,false,false);
    waits.remove("c/host:2");
    waits.remove("a/host:1");
    waits.add("c/","c/host:3",{"a/host:2","a/py:2"},true,false,false);
    References refs;
    Wire wire;
    Session peer(wire,"peer","host",1,refs,
        [&](auto&,auto&,auto&){return peer.control("nested");},[&](Millis){peer.receive();});
    Json token=refs.callback([](auto&){return 1;});
    auto prior=refs.encode(peer,token).at("value").at("id").get<uint64_t>();
    auto unsupported=refs.decode(peer,{{"type","bytes"},{"value","YQ=="}});
    rejects([&]{refs.encode(peer,Json::array({token,token,unsupported}));},"does not support");
    refs.release(peer,prior,1);
    refs.sweep();
    rejects([&]{refs.call(token,Json::array());},"");
    wire.incoming.push_back({{"op","invoke"},{"id","peer:1"},{"target",""},{"method","outer"},
        {"sync",true},{"path",Json::array()},{"args",{{"type","data"},{"value",Json::array()}}}});
    peer.receive();
    require(wire.sent.size()==2 && wire.sent.back().at("error").at("name")=="SyncWaitCycle","forwarded a wait cycle");
    peer.set_timeout(2ms);
    rejects([&]{peer.control("slow");},"timed out");
    require(wire.sent.back().at("op")=="cancel","timeout did not cancel");
    wire.incoming.push_back({{"op","ack"},{"id",wire.sent.back().at("id")}});
    peer.receive();
    require(peer.fault.empty(),"late cancellation response");
    Wire dead;
    Session other(dead,"peer","host",2,refs,{},[&](Millis){other.fault="disconnected";});
    rejects([&]{other.control("slow");},"disconnected");
    rejects([&]{other.control("retry");},"disconnected");
    require(dead.sent.size()==2,"call replayed on dead session");
}
}
int main() {
    try {
        RUTIS_CHECKED(lifecycle);
        RUTIS_CHECKED(lost);
        RUTIS_CHECKED(timers);
        RUTIS_CHECKED(managed_intervals);
        RUTIS_CHECKED(events);
        RUTIS_CHECKED(protocol);
        RUTIS_CHECKED(concurrent_unload);
        RUTIS_CHECKED(cancel_forwarded);
    } catch (const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
}
